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

void test_s119_translate_modes_capability_and_direction_gate() {
    const std::string tok = "s119-dict-modes-token-0123456789abcdef";

    // 1. Definition-only uk -> en pack: Lookup works, Translate is omitted from capabilities and returns 422.
    {
        TempDir dir("holos_dict_s119_defs");
        {
            std::ofstream out(dir.path / "uk_en_defs.hdict");
            out << "# id: defs-only\n# name: Defs Only\n# source_lang: uk\n# target_lang: en\n"
                << "маяк\tмая́к\tіменник\tНавігаційна споруда\n";
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        const auto caps = http_request(gw.port(), "GET", "/v1/capabilities", tok);
        assert(caps.status == 200);
        const auto dict_cap = Json::parse(caps.body)["dictionary"];
        assert(dict_cap["modes"] == Json::array({"lookup"}));
        assert(dict_cap["sources"].size() == 1);
        assert(dict_cap["sources"][0]["modes"] == Json::array({"lookup"}));
        bool saw_uk_en = false;
        bool saw_uk_uk = false;
        for (const auto& lp : dict_cap["languagePairs"]) {
            if (lp["source"] == "uk" && lp["target"] == "en") {
                saw_uk_en = true;
                assert(lp["modes"] == Json::array({"lookup"}));
            } else if (lp["source"] == "uk" && lp["target"] == "uk") {
                saw_uk_uk = true;
                assert(lp["modes"] == Json::array({"lookup"}));
            }
        }
        assert(saw_uk_en && saw_uk_uk);

        const auto lk = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"маяк","source_lang":"uk","target_lang":"en","mode":"lookup"})");
        assert(lk.status == 200);
        const auto lk_j = Json::parse(lk.body);
        assert(lk_j["status"] == "found");
        assert(lk_j["entries"][0]["definition"] == "Навігаційна споруда");

        const auto mono = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"маяк","source_lang":"uk","target_lang":"uk","mode":"lookup"})");
        assert(mono.status == 200);
        assert(Json::parse(mono.body)["status"] == "found");

        const auto tr = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"маяк","source_lang":"uk","target_lang":"en","mode":"translate"})");
        assert(tr.status == 422);
        assert(Json::parse(tr.body)["error"] == "unsupported_language_pair");

        gw.stop();
        server.join();
    }

    // 2. Mixed pack (one translated row + one definition-only row): Translate advertised, untranslated word returns 200 not_found.
    {
        TempDir dir("holos_dict_s119_mixed");
        {
            std::ofstream out(dir.path / "uk_en_mixed.hdict");
            out << "# id: mixed-pack\n# name: Mixed Pack\n# source_lang: uk\n# target_lang: en\n"
                << "маяк\tмая́к\tіменник\tНавігаційна споруда\t\n"
                << "човен\tчо́вен\tіменник\tМале судно\tboat\n";
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        const auto caps = http_request(gw.port(), "GET", "/v1/capabilities", tok);
        assert(caps.status == 200);
        const auto dict_cap = Json::parse(caps.body)["dictionary"];
        assert(dict_cap["modes"] == Json::array({"lookup", "translate"}));
        for (const auto& lp : dict_cap["languagePairs"]) {
            if (lp["source"] == "uk" && lp["target"] == "en") {
                assert(lp["modes"] == Json::array({"lookup", "translate"}));
            }
        }

        const auto tr_ok = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"човен","source_lang":"uk","target_lang":"en","mode":"translate"})");
        assert(tr_ok.status == 200);
        assert(Json::parse(tr_ok.body)["status"] == "found");
        assert(Json::parse(tr_ok.body)["translation"] == "boat");

        const auto tr_miss = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"маяк","source_lang":"uk","target_lang":"en","mode":"translate"})");
        assert(tr_miss.status == 200);
        assert(Json::parse(tr_miss.body)["status"] == "not_found");

        gw.stop();
        server.join();
    }

    // 3. Two packs for the same direction (one defs-only, one translated): direction aggregates translate support.
    {
        TempDir dir("holos_dict_s119_two_packs");
        {
            std::ofstream out(dir.path / "01_defs.hdict");
            out << "# id: pack-defs\n# name: Pack Defs\n# source_lang: uk\n# target_lang: en\n"
                << "маяк\tмая́к\tіменник\tНавігаційна споруда\n";
        }
        {
            std::ofstream out(dir.path / "02_trans.hdict");
            out << "# id: pack-trans\n# name: Pack Trans\n# source_lang: uk\n# target_lang: en\n"
                << "міст\tміст\tіменник\tПерехід через річку\tbridge\n";
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        const auto caps = http_request(gw.port(), "GET", "/v1/capabilities", tok);
        assert(caps.status == 200);
        const auto dict_cap = Json::parse(caps.body)["dictionary"];
        assert(dict_cap["modes"] == Json::array({"lookup", "translate"}));
        assert(dict_cap["sources"][0]["modes"] == Json::array({"lookup"}));
        assert(dict_cap["sources"][1]["modes"] == Json::array({"lookup", "translate"}));
        for (const auto& lp : dict_cap["languagePairs"]) {
            if (lp["source"] == "uk" && lp["target"] == "en") {
                assert(lp["modes"] == Json::array({"lookup", "translate"}));
            }
        }

        const auto lk_def = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"маяк","source_lang":"uk","target_lang":"en","mode":"lookup"})");
        assert(lk_def.status == 200 && Json::parse(lk_def.body)["status"] == "found");

        const auto tr_def = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"маяк","source_lang":"uk","target_lang":"en","mode":"translate"})");
        assert(tr_def.status == 200 && Json::parse(tr_def.body)["status"] == "not_found");

        const auto tr_ok = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"міст","source_lang":"uk","target_lang":"en","mode":"translate"})");
        assert(tr_ok.status == 200 && Json::parse(tr_ok.body)["translation"] == "bridge");

        gw.stop();
        server.join();
    }
}

void test_s120_unicode_canonical_equivalence_over_http() {
    const std::string tok = "s120-dict-nfc-token-0123456789abcdef01";

    auto run_suite = [&](bool decomposed_pack_keys) {
        TempDir dir("holos_dict_s120");
        {
            std::ofstream out(dir.path / "uk_en.hdict");
            out << "# id: s120-uk-en\n# name: S120 UK-EN\n# source_lang: uk\n# target_lang: en\n";
            if (decomposed_pack_keys) {
                out << "по\xD1\x96\xCC\x88зд\tпо\xD1\x96\xCC\x88\xCC\x81зд\tіменник\tЗалізничний транспорт.\ttrain\n"
                    << "ми\xD0\xB8\xCC\x86\tми\xD0\xB8\xCC\x86\tдієслово\tНаказовий спосіб.\twash\n";
            } else {
                out << "поїзд\tпої\xCC\x81зд\tіменник\tЗалізничний транспорт.\ttrain\n"
                    << "мий\tмий\tдієслово\tНаказовий спосіб.\twash\n";
            }
            out << "бік\tбік\tіменник\tСторона.\tside\n"
                << "мии\tмии\tвигук\tКонтрольний ключ.\tmimic\n"
                << "замок\tза\xCC\x81мок\tіменник\tУкріплена споруда.\t\n"
                << "замок\tзамо\xCC\x81к\tіменник\tПристрій для замикання.\tlock\n";
        }
        {
            std::ofstream out(dir.path / "de_uk.hdict");
            out << "# id: s120-de-uk\n# name: S120 DE-UK\n# source_lang: de\n# target_lang: uk\n";
            if (decomposed_pack_keys) {
                out << "scho\xCC\x88n\tscho\xCC\x88n\tприкметник\tЕстетично приємний.\tгарний\n";
            } else {
                out << "schön\tschön\tприкметник\tЕстетично приємний.\tгарний\n";
            }
            out << "schon\tschon\tприслівник\tЧасова частка.\tвже\n";
        }

        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        auto post = [&](const Json& payload) {
            const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok, payload.dump());
            assert(res.status == 200);
            return Json::parse(res.body);
        };

        // 1. Ukrainian поїзд (NFC & NFD) in both lookup and translate
        for (const std::string text : {std::string("поїзд"), std::string("по\xD1\x96\xCC\x88зд"),
                                       std::string("по\xD1\x96\xCC\x88\xCC\x81зд")}) {
            for (const char* mode : {"lookup", "translate"}) {
                const auto j = post({{"text", text}, {"source_lang", "uk"}, {"target_lang", "en"}, {"mode", mode}});
                assert(j["status"] == "found");
                assert(j["query"] == text);
                assert(j["normalized_query"] == "поїзд");
                assert(j["translation"] == "train");
            }
        }

        // 2. German schön (NFC & NFD) vs unaccented control schon
        for (const std::string text : {std::string("schön"), std::string("scho\xCC\x88n")}) {
            for (const char* mode : {"lookup", "translate"}) {
                const auto j = post({{"text", text}, {"source_lang", "de"}, {"target_lang", "uk"}, {"mode", mode}});
                assert(j["status"] == "found");
                assert(j["query"] == text);
                assert(j["normalized_query"] == "schön");
                assert(j["translation"] == "гарний");
            }
        }
        const auto ctrl_schon = post({{"text", "schon"}, {"source_lang", "de"}, {"target_lang", "uk"}, {"mode", "translate"}});
        assert(ctrl_schon["status"] == "found");
        assert(ctrl_schon["translation"] == "вже");

        // 3. Preserve Ukrainian ї/і and й/и distinctions
        const auto bik_nfd = post({{"text", "б\xD1\x96\xCC\x88к"}, {"source_lang", "uk"}, {"target_lang", "en"}, {"mode", "translate"}});
        assert(bik_nfd["status"] == "not_found");
        const auto myj_nfd = post({{"text", "ми\xD0\xB8\xCC\x86"}, {"source_lang", "uk"}, {"target_lang", "en"}, {"mode", "translate"}});
        assert(myj_nfd["status"] == "found" && myj_nfd["translation"] == "wash");
        const auto myy_ctrl = post({{"text", "мии"}, {"source_lang", "uk"}, {"target_lang", "en"}, {"mode", "translate"}});
        assert(myy_ctrl["status"] == "found" && myy_ctrl["translation"] == "mimic");

        // 4. Preserve explicit stress selection for за́мок (untranslated) vs замо́к
        const auto castle = post({{"text", "за\xCC\x81мок"}, {"source_lang", "uk"}, {"target_lang", "en"}, {"mode", "translate"}});
        assert(castle["status"] == "not_found");
        const auto lock = post({{"text", "замо\xCC\x81к"}, {"source_lang", "uk"}, {"target_lang", "en"}, {"mode", "translate"}});
        assert(lock["status"] == "found" && lock["translation"] == "lock");

        gw.stop();
        server.join();
    };

    run_suite(false);
    run_suite(true);
}

void test_s133_explicit_stress_before_monolingual_fallback() {
    const std::string tok = "s133-dict-stress-fallback-0123456789abcd";

    // Case 1: uk->uk has замо́к (lock), uk->en has за́мок (castle).
    {
        TempDir dir("holos_dict_s133_split");
        {
            std::ofstream out(dir.path / "01_uk_en.hdict");
            out << "# id: s133-uk-en\n# name: S133 UK-EN\n# source_lang: uk\n# target_lang: en\n"
                << "замок\tза\xCC\x81мок\tіменник\tУкріплена споруда.\tcastle\n"
                << "вежа\tве\xCC\x81жа\tіменник\tВисока споруда.\ttower\n";
        }
        {
            std::ofstream out(dir.path / "02_uk_uk.hdict");
            out << "# id: s133-uk-uk\n# name: S133 UK-UK\n# source_lang: uk\n# target_lang: uk\n"
                << "замок\tзамо\xCC\x81к\tіменник\tПристрій для замикання дверей.\n";
        }

        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        auto post = [&](const Json& payload) {
            const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok, payload.dump());
            assert(res.status == 200);
            return Json::parse(res.body);
        };

        // Explicitly stressed за́мок and «за́мок» in uk->uk lookup must surface the castle sense first.
        for (const char* q : {"за\xCC\x81мок", "«за\xCC\x81мок»"}) {
            const auto j = post({{"text", q}, {"source_lang", "uk"}, {"target_lang", "uk"}, {"mode", "lookup"}});
            assert(j["status"] == "found");
            assert(!j["entries"].empty());
            assert(j["entries"][0]["stressed"] == "за\xCC\x81мок");
            assert(j["entries"][0]["definition"] == "Укріплена споруда.");
            assert(j["entries"][0]["source_lang"] == "uk");
            assert(j["entries"][0]["target_lang"] == "en");
            assert(j["entries"][0]["source_id"] == "s133-uk-en");
        }

        // Control: замо́к still resolves directly from uk->uk monolingual pack.
        const auto lock = post({{"text", "замо\xCC\x81к"}, {"source_lang", "uk"}, {"target_lang", "uk"}, {"mode", "lookup"}});
        assert(lock["status"] == "found");
        assert(lock["entries"].size() == 1);
        assert(lock["entries"][0]["stressed"] == "замо\xCC\x81к");
        assert(lock["entries"][0]["target_lang"] == "uk");
        assert(lock["entries"][0]["source_id"] == "s133-uk-uk");

        // Control: unstressed замок preserves monolingual precedence.
        const auto un = post({{"text", "замок"}, {"source_lang", "uk"}, {"target_lang", "uk"}, {"mode", "lookup"}});
        assert(un["status"] == "found");
        assert(un["entries"].size() == 1);
        assert(un["entries"][0]["target_lang"] == "uk");

        // Control: complete lemma miss вежа still falls back to bilingual uk->en.
        const auto miss = post({{"text", "вежа"}, {"source_lang", "uk"}, {"target_lang", "uk"}, {"mode", "lookup"}});
        assert(miss["status"] == "found");
        assert(miss["entries"][0]["translation"] == "tower");
        assert(miss["entries"][0]["target_lang"] == "en");

        gw.stop();
        server.join();
    }

    // Case 2: Both packs contain exact stressed за́мок -> direct monolingual takes precedence.
    {
        TempDir dir("holos_dict_s133_both");
        {
            std::ofstream out(dir.path / "01_uk_en.hdict");
            out << "# id: s133-b-en\n# name: S133 Both EN\n# source_lang: uk\n# target_lang: en\n"
                << "замок\tза\xCC\x81мок\tіменник\tBilingual castle.\tcastle\n";
        }
        {
            std::ofstream out(dir.path / "02_uk_uk.hdict");
            out << "# id: s133-b-uk\n# name: S133 Both UK\n# source_lang: uk\n# target_lang: uk\n"
                << "замок\tза\xCC\x81мок\tіменник\tMonolingual castle.\n";
        }

        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"за́мок","source_lang":"uk","target_lang":"uk","mode":"lookup"})");
        assert(res.status == 200);
        const auto j = Json::parse(res.body);
        assert(j["status"] == "found");
        assert(j["entries"].size() == 1);
        assert(j["entries"][0]["target_lang"] == "uk");
        assert(j["entries"][0]["definition"] == "Monolingual castle.");

        gw.stop();
        server.join();
    }
}

void test_s121_bounded_lookup_results_over_http() {
    const std::string tok = "s121-dict-bound-token-0123456789abcdef";

    // 1. Many short rows (1,600 distinct matches) bounded under Reader's 20,000-value BoundedJson limit.
    {
        TempDir dir("holos_dict_s121_many");
        {
            std::ofstream out(dir.path / "uk_en_many.hdict");
            out << "# id: s121-many\n# name: S121 Many\n# source_lang: uk\n# target_lang: en\n";
            out << "ключ\tклю\xCC\x81ч\tіменник\tПерше наголошене значення.\tkey_stressed\n";
            for (int i = 1; i <= 1599; ++i) {
                out << "ключ\tключ\tіменник\tВизначення номер " << i << ".\tkey_" << i << "\n";
            }
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        const auto caps = http_request(gw.port(), "GET", "/v1/capabilities", tok);
        assert(caps.status == 200);
        const auto dict_cap = Json::parse(caps.body)["dictionary"];
        assert(dict_cap["maxResultEntries"] == holos::max_dictionary_result_entries);
        assert(dict_cap["maxResponseBytes"] == holos::max_dictionary_response_bytes);

        const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"ключ","source_lang":"uk","target_lang":"en","mode":"translate"})");
        assert(res.status == 200);
        assert(res.body.size() <= holos::max_dictionary_response_bytes);
        const auto j = Json::parse(res.body);
        assert(j["status"] == "ambiguous");
        assert(j["total_matches"] == 1600);
        assert(j["returned_matches"] == holos::max_dictionary_result_entries);
        assert(j["truncated"] == true);
        assert(j["entries"].size() == holos::max_dictionary_result_entries);
        assert(!j["translation"].get<std::string>().empty());

        // Stress precedence preserved when ranking before truncation.
        const auto stressed_res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"клю́ч","source_lang":"uk","target_lang":"en","mode":"translate"})");
        assert(stressed_res.status == 200);
        const auto sj = Json::parse(stressed_res.body);
        assert(sj["status"] == "found");
        assert(sj["entries"].size() == 1);
        assert(sj["translation"] == "key_stressed");
        assert(sj["truncated"] == false);

        // Optional paging window returns bounded slice with truncated=true.
        const auto paged = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"ключ","source_lang":"uk","target_lang":"en","mode":"translate","offset":100,"limit":25})");
        assert(paged.status == 200);
        const auto pj = Json::parse(paged.body);
        assert(pj["status"] == "ambiguous");
        assert(pj["total_matches"] == 1600);
        assert(pj["returned_matches"] == 25);
        assert(pj["truncated"] == true);
        assert(pj["entries"].size() == 25);
        assert(pj["entries"][0]["translation"] != j["entries"][0]["translation"]);

        gw.stop();
        server.join();
    }

    // 2. Long fields exercise the serialized byte budget cleanly.
    {
        TempDir dir("holos_dict_s121_long");
        const std::string long_def(10 * 1024, 'd');
        {
            std::ofstream out(dir.path / "uk_en_long.hdict");
            out << "# id: s121-long\n# name: S121 Long\n# source_lang: uk\n# target_lang: en\n";
            for (int i = 1; i <= 30; ++i) {
                out << "довгий\tдовгий\tіменник\t" << long_def << "_" << i << "\tlong_" << i << "\n";
            }
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"довгий","source_lang":"uk","target_lang":"en","mode":"lookup"})");
        assert(res.status == 200);
        assert(res.body.size() <= holos::max_dictionary_response_bytes);
        const auto j = Json::parse(res.body);
        assert(j["status"] == "ambiguous");
        assert(j["total_matches"] == 30);
        assert(j["returned_matches"].get<std::size_t>() >= 1);
        assert(j["returned_matches"].get<std::size_t>() < 30);
        assert(j["entries"].size() == j["returned_matches"].get<std::size_t>());
        assert(j["truncated"] == true);

        gw.stop();
        server.join();
    }
}

void test_s165_single_codepoint_lookup_and_translate() {
    const std::string tok = "s165-single-cp-token-0123456789abcdef";
    TempDir dir("holos_dict_s165");
    {
        std::ofstream out(dir.path / "uk_en.hdict");
        out << "# id: s165-uk-en\n# name: S165 UK-EN\n# source_lang: uk\n# target_lang: en\n";
        out << "я\tя\tpron\tfirst person\tI\n";
        out << "і\tі\tconj\tconjunction\tand\n";
        out << "ми\tми\tpron\tfirst plural\twe\n";
        out << "книга\tкни\xCC\x81га\tnoun\tbook def\tbook\n";
    }
    {
        std::ofstream out(dir.path / "en_uk.hdict");
        out << "# id: s165-en-uk\n# name: S165 EN-UK\n# source_lang: en\n# target_lang: uk\n";
        out << "I\tI\tpron\tfirst person\tя\n";
        out << "a\ta\tart\tindefinite article\tодин\n";
        out << "we\twe\tpron\tfirst plural\tми\n";
        out << "dog\tdog\tnoun\tcanine\tсобака\n";
    }

    auto svc = std::make_shared<holos::DictionaryService>(dir.path);

    // Direct native service checks: UK -> EN 1-code-point keys in both lookup and translate.
    for (const std::string& mode : {"lookup", "translate"}) {
        {
            const auto r = svc->lookup({"я", "uk", "en", mode, false, std::nullopt, 0, std::nullopt});
            assert(r.status == "found");
            assert(r.entries.size() == 1);
            assert(r.entries[0].headword == "я");
            assert(r.translation == "I");
        }
        {
            const auto r = svc->lookup({"і", "uk", "en", mode, false, std::nullopt, 0, std::nullopt});
            assert(r.status == "found");
            assert(r.entries.size() == 1);
            assert(r.entries[0].headword == "і");
            assert(r.translation == "and");
        }
        {
            const auto r = svc->lookup({"ми", "uk", "en", mode, false, std::nullopt, 0, std::nullopt});
            assert(r.status == "found");
            assert(r.entries.size() == 1);
            assert(r.translation == "we");
        }
        // EN -> UK 1-code-point keys.
        {
            const auto r = svc->lookup({"I", "en", "uk", mode, false, std::nullopt, 0, std::nullopt});
            assert(r.status == "found");
            assert(r.entries.size() == 1);
            assert(r.translation == "я");
        }
        {
            const auto r = svc->lookup({"a", "en", "uk", mode, false, std::nullopt, 0, std::nullopt});
            assert(r.status == "found");
            assert(r.entries.size() == 1);
            assert(r.translation == "один");
        }
        // Missing 1-code-point key and punctuation-only input remain not_found.
        {
            const auto miss = svc->lookup({"у", "uk", "en", mode, false, std::nullopt, 0, std::nullopt});
            assert(miss.status == "not_found");
            assert(miss.entries.empty());
        }
        {
            const auto punct = svc->lookup({"...", "uk", "en", mode, false, std::nullopt, 0, std::nullopt});
            assert(punct.status == "not_found");
            assert(punct.entries.empty());
        }
        // Inflected multi-code-point controls remain unchanged.
        {
            const auto uk_inf = svc->lookup({"книги", "uk", "en", mode, false, std::nullopt, 0, std::nullopt});
            assert(uk_inf.status == "found");
            assert(uk_inf.translation == "book");
        }
        {
            const auto en_inf = svc->lookup({"dogs", "en", "uk", mode, false, std::nullopt, 0, std::nullopt});
            assert(en_inf.status == "found");
            assert(en_inf.translation == "собака");
        }
    }

    // HTTP gateway checks.
    auto engine = std::make_shared<DummyEngine>();
    holos::AudioAddonEngines addons;
    addons.dictionary_service = svc;
    holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
    std::thread server([&] { gw.serve(); });

    for (const std::string& mode : {"lookup", "translate"}) {
        const auto r_ya = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"я","source_lang":"uk","target_lang":"en","mode":")" + mode + R"(","allow_external_transfer":false})");
        assert(r_ya.status == 200);
        const auto j_ya = Json::parse(r_ya.body);
        assert(j_ya["status"] == "found");
        assert(j_ya["entries"].size() == 1);
        assert(j_ya["translation"] == "I");

        const auto r_i = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"і","source_lang":"uk","target_lang":"en","mode":")" + mode + R"(","allow_external_transfer":false})");
        assert(r_i.status == 200);
        const auto j_i = Json::parse(r_i.body);
        assert(j_i["status"] == "found");
        assert(j_i["entries"].size() == 1);
        assert(j_i["translation"] == "and");

        const auto r_en_i = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"I","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
        assert(r_en_i.status == 200);
        const auto j_en_i = Json::parse(r_en_i.body);
        assert(j_en_i["status"] == "found");
        assert(j_en_i["entries"].size() == 1);
        assert(j_en_i["translation"] == "я");

        const auto r_en_a = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            R"({"text":"a","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
        assert(r_en_a.status == 200);
        const auto j_en_a = Json::parse(r_en_a.body);
        assert(j_en_a["status"] == "found");
        assert(j_en_a["entries"].size() == 1);
        assert(j_en_a["translation"] == "один");
    }

    gw.stop();
    server.join();
}

void test_s172_devanagari_vowel_signs_lookup_and_translate() {
    const std::string tok = "s172-devanagari-token-0123456789abcdef";

    // 1. Full pack: कल, कला, कली, कमल remain distinct in both lookup and translate, including with punctuation.
    {
        TempDir dir("holos_dict_s172_full");
        {
            std::ofstream out(dir.path / "hi_en.hdict");
            out << "# id: s172-hi-en\n# name: S172 HI-EN\n# source_lang: hi\n# target_lang: en\n";
            out << "कल\tकल\tadv\tTime word.\ttomorrow\n";
            out << "कला\tकला\tnoun\tCreative work.\tart\n";
            out << "कली\tकली\tnoun\tUnopened flower.\tbud\n";
            out << "कमल\tकमल\tnoun\tWater flower.\tlotus\n";
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        struct Case { std::string query; std::string expected_norm; std::string expected_trans; };
        const std::vector<Case> cases = {
            {"कल", "कल", "tomorrow"},
            {"कला", "कला", "art"},
            {"«कला»", "कला", "art"},
            {"कली", "कली", "bud"},
            {"\"कली,\"", "कली", "bud"},
            {"कमल", "कमल", "lotus"},
        };
        for (const std::string& mode : {"lookup", "translate"}) {
            for (const auto& c : cases) {
                const Json body = {
                    {"text", c.query},
                    {"source_lang", "hi"},
                    {"target_lang", "en"},
                    {"mode", mode},
                    {"allow_external_transfer", false},
                };
                const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok, body.dump());
                assert(res.status == 200);
                const auto j = Json::parse(res.body);
                assert(j["status"] == "found");
                assert(j["normalized_query"] == c.expected_norm);
                assert(j["entries"].size() == 1);
                assert(j["entries"][0]["headword"] == c.expected_norm);
                assert(j["translation"] == c.expected_trans);
            }
        }
        gw.stop();
        server.join();
    }

    // 2. Plain-only pack (कल, कमल): querying कला or कली must return not_found, not tomorrow.
    {
        TempDir dir("holos_dict_s172_plain");
        {
            std::ofstream out(dir.path / "hi_en.hdict");
            out << "# id: s172-plain\n# source_lang: hi\n# target_lang: en\n";
            out << "कल\tकल\tadv\tTime word.\ttomorrow\n";
            out << "कमल\tकमल\tnoun\tWater flower.\tlotus\n";
        }
        holos::DictionaryService svc(dir.path);
        for (const std::string& mode : {"lookup", "translate"}) {
            for (const std::string& q : {"कला", "कली"}) {
                const auto r = svc.lookup({q, "hi", "en", mode, false, std::nullopt, 0, std::nullopt});
                assert(r.status == "not_found");
                assert(r.entries.empty());
            }
            const auto lotus = svc.lookup({"कमल", "hi", "en", mode, false, std::nullopt, 0, std::nullopt});
            assert(lotus.status == "found");
            assert(lotus.translation == "lotus");
        }
    }

    // 3. Marked-only pack (कला, कली, कमल): querying कल must return not_found, not art/bud.
    {
        TempDir dir("holos_dict_s172_marked");
        {
            std::ofstream out(dir.path / "hi_en.hdict");
            out << "# id: s172-marked\n# source_lang: hi\n# target_lang: en\n";
            out << "कला\tकला\tnoun\tCreative work.\tart\n";
            out << "कली\tकली\tnoun\tUnopened flower.\tbud\n";
            out << "कमल\tकमल\tnoun\tWater flower.\tlotus\n";
        }
        holos::DictionaryService svc(dir.path);
        for (const std::string& mode : {"lookup", "translate"}) {
            const auto r = svc.lookup({"कल", "hi", "en", mode, false, std::nullopt, 0, std::nullopt});
            assert(r.status == "not_found");
            assert(r.entries.empty());
        }
    }

    // 4. Control: Ukrainian stress, apostrophe variants, NFC equivalence, and standalone marks.
    assert(holos::DictionaryService::normalize_for_lookup("«м’яч»") == "м'яч");
    assert(holos::DictionaryService::normalize_for_lookup("за\xCC\x81мок") == "замок");
    assert(holos::DictionaryService::normalize_for_lookup("і\xCC\x88") == "ї");
    assert(holos::DictionaryService::normalize_for_lookup("\xE0\xA4\xBE").empty());
}

void test_s168_split_pack_stressed_homograph_translate() {
    const std::string tok = "s168-split-pack-token-0123456789abcdef";

    auto run_split_case = [&](const std::string& defs_file, const std::string& trans_file, bool defs_has_other_trans) {
        TempDir dir("holos_dict_s168_" + defs_file + "_" + (defs_has_other_trans ? "mix" : "defonly"));
        {
            std::ofstream out(dir.path / defs_file);
            out << "# id: s168-defs\n# name: S168 Defs\n# source_lang: uk\n# target_lang: en\n";
            out << "замок\tза\xCC\x81мок\tnoun\tFortified castle.\t\n";
            if (defs_has_other_trans) {
                out << "кіт\tкі\xCC\x81т\tnoun\tDomestic cat.\tcat\n";
            }
        }
        {
            std::ofstream out(dir.path / trans_file);
            out << "# id: s168-trans\n# name: S168 Trans\n# source_lang: uk\n# target_lang: en\n";
            out << "замок\tзамо\xCC\x81к\tnoun\tLocking mechanism.\tlock\n";
        }

        auto svc = std::make_shared<holos::DictionaryService>(dir.path);
        // Per-source modes must stay accurate: definition-only pack does not falsely advertise translate.
        const auto sources = svc->sources();
        for (const auto& s : sources) {
            if (s.id == "s168-defs") {
                const bool has_tr = std::find(s.modes.begin(), s.modes.end(), "translate") != s.modes.end();
                assert(has_tr == defs_has_other_trans);
            }
        }

        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = svc;
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        // Explicitly stressed за́мок in translate mode -> 200 not_found (never falls back to lock).
        for (const std::string& q : {"за\xCC\x81мок", "«за\xCC\x81мок»"}) {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":")" + q + R"(","source_lang":"uk","target_lang":"en","mode":"translate","allow_external_transfer":false})");
            assert(r.status == 200);
            const auto j = Json::parse(r.body);
            assert(j["status"] == "not_found");
            assert(j["entries"].empty());
            assert(j["translation"].get<std::string>().empty());
        }

        // Lookup mode ranks exact stressed castle sense first.
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                "{\"text\":\"за\xCC\x81мок\",\"source_lang\":\"uk\",\"target_lang\":\"en\",\"mode\":\"lookup\",\"allow_external_transfer\":false}");
            assert(r.status == 200);
            const auto j = Json::parse(r.body);
            assert(j["status"] == "found");
            assert(!j["entries"].empty());
            assert(j["entries"][0]["definition"] == "Fortified castle.");
        }

        // Controls: замо́к and unstressed замок still translate to lock.
        for (const std::string& q : {"замо\xCC\x81к", "замок"}) {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":")" + q + R"(","source_lang":"uk","target_lang":"en","mode":"translate","allow_external_transfer":false})");
            assert(r.status == 200);
            const auto j = Json::parse(r.body);
            assert(j["status"] == "found");
            assert(j["translation"] == "lock");
        }

        gw.stop();
        server.join();
    };

    run_split_case("01_defs.hdict", "02_trans.hdict", false);
    run_split_case("02_defs.hdict", "01_trans.hdict", false);
    run_split_case("01_defs.hdict", "02_trans.hdict", true);

    // Control: direction with only definition-only packs still returns 422 unsupported_language_pair.
    {
        TempDir dir("holos_dict_s168_no_trans");
        {
            std::ofstream out(dir.path / "01_defs.hdict");
            out << "# id: s168-def-only\n# source_lang: uk\n# target_lang: en\n";
            out << "замок\tза\xCC\x81мок\tnoun\tFortified castle.\t\n";
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
            "{\"text\":\"за\xCC\x81мок\",\"source_lang\":\"uk\",\"target_lang\":\"en\",\"mode\":\"translate\",\"allow_external_transfer\":false}");
        assert(r.status == 422);
        const auto j = Json::parse(r.body);
        assert(j["error"] == "unsupported_language_pair");

        gw.stop();
        server.join();
    }
}

void test_s169_resolved_source_language_morphology() {
    const std::string tok = "s169-lang-morph-token-0123456789abcdef";

    // 1. Spanish pack with only "me" (no "mes"): querying "mes" with source_lang="es" must NOT match "me".
    {
        TempDir dir("holos_dict_s169_es_only_me");
        {
            std::ofstream out(dir.path / "es_uk.hdict");
            out << "# id: s169-es-uk\n# name: S169 ES-UK\n# source_lang: es\n# target_lang: uk\n";
            out << "me\tme\tpron\tSpanish pronoun me.\tмене\n";
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        for (const std::string& mode : {"lookup", "translate"}) {
            const auto r_mes = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"mes","source_lang":"es","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r_mes.status == 200);
            const auto j_mes = Json::parse(r_mes.body);
            assert(j_mes["status"] == "not_found");
            assert(j_mes["entries"].empty());

            // Exact match "me" still works.
            const auto r_me = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"me","source_lang":"es","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r_me.status == 200);
            const auto j_me = Json::parse(r_me.body);
            assert(j_me["status"] == "found");
            assert(j_me["translation"] == "мене");
        }

        gw.stop();
        server.join();
    }

    // 2. Spanish pack with both "me" and "mes": querying "mes" must return only "mes" (found, not ambiguous).
    {
        TempDir dir("holos_dict_s169_es_both");
        {
            std::ofstream out(dir.path / "es_uk.hdict");
            out << "# id: s169-es-uk-both\n# name: S169 ES-UK Both\n# source_lang: es\n# target_lang: uk\n";
            out << "me\tme\tpron\tSpanish pronoun me.\tмене\n";
            out << "mes\tmes\tnoun\tCalendar month.\tмісяць\n";
        }
        {
            std::ofstream out(dir.path / "en_uk.hdict");
            out << "# id: s169-en-uk\n# source_lang: en\n# target_lang: uk\n";
            out << "dog\tdog\tnoun\tCanine.\tсобака\n";
        }
        {
            std::ofstream out(dir.path / "uk_en.hdict");
            out << "# id: s169-uk-en\n# source_lang: uk\n# target_lang: en\n";
            out << "книга\tкни\xCC\x81га\tnoun\tBook.\tbook\n";
        }

        holos::DictionaryService svc(dir.path);
        for (const std::string& mode : {"lookup", "translate"}) {
            const auto es_mes = svc.lookup({"mes", "es", "uk", mode, false, std::nullopt, 0, std::nullopt});
            assert(es_mes.status == "found");
            assert(es_mes.entries.size() == 1);
            assert(es_mes.entries[0].lemma == "mes");
            assert(es_mes.translation == "місяць");

            // Controls: English and Ukrainian morphology still work for explicit and auto source_lang.
            for (const std::string& en_src : {"en", "auto"}) {
                const auto en_dogs = svc.lookup({"dogs", en_src, "uk", mode, false, std::nullopt, 0, std::nullopt});
                assert(en_dogs.status == "found");
                assert(en_dogs.entries.size() == 1);
                assert(en_dogs.entries[0].lemma == "dog");
                assert(en_dogs.translation == "собака");
            }
            for (const std::string& uk_src : {"uk", "auto"}) {
                const auto uk_books = svc.lookup({"книги", uk_src, "en", mode, false, std::nullopt, 0, std::nullopt});
                assert(uk_books.status == "found");
                assert(uk_books.entries.size() == 1);
                assert(uk_books.entries[0].lemma == "книга");
                assert(uk_books.translation == "book");
            }
        }
    }
}

void test_s156_structured_entry_dedup_key() {
    const std::string tok = "s156-dedup-token-0123456789abcdef";
    TempDir dir("holos_dict_s156_dedup");
    {
        std::ofstream out(dir.path / "en_uk.hdict");
        out << "# id: s156-en-uk\n# name: S156 EN-UK\n# source_lang: en\n# target_lang: uk\n";
        // Distinct examples + exact duplicate.
        out << "quay\tquay\tnoun\tStone landing place.\tпричал\tThe ferry docked at the stone quay.\n";
        out << "quay\tquay\tnoun\tStone landing place.\tпричал\tCargo crates lined the harbor quay.\n";
        out << "quay\tquay\tnoun\tStone landing place.\tпричал\tThe ferry docked at the stone quay.\n";
        // Pipe delimiter collision regression: "space|mooring" + "причал" vs "space" + "mooring|причал".
        out << "berth\tberth\tnoun\tspace|mooring\tпричал\t\n";
        out << "berth\tberth\tnoun\tspace\tmooring|причал\t\n";
        // Distinct translations sharing definition (S77 control).
        out << "dock\tdock\tnoun\tHarbor structure.\tдок\t\n";
        out << "dock\tdock\tnoun\tHarbor structure.\tпристань\t\n";
        // Exact duplicate control.
        out << "wharf\twharf\tnoun\tTimber landing.\tверф\tOld timber wharf.\n";
        out << "wharf\twharf\tnoun\tTimber landing.\tверф\tOld timber wharf.\n";
    }

    auto engine = std::make_shared<DummyEngine>();
    holos::AudioAddonEngines addons;
    addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
    holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
    std::thread server([&] { gw.serve(); });

    for (const std::string& mode : {"lookup", "translate"}) {
        // quay: 2 distinct examples preserved, 3rd exact duplicate collapsed.
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"quay","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r.status == 200);
            const auto j = Json::parse(r.body);
            assert(j["entries"].size() == 2);
            assert(j["entries"][0]["example"] == "The ferry docked at the stone quay.");
            assert(j["entries"][1]["example"] == "Cargo crates lined the harbor quay.");
        }
        // berth: literal '|' across adjacent fields must not collide.
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"berth","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r.status == 200);
            const auto j = Json::parse(r.body);
            assert(j["entries"].size() == 2);
            assert(j["entries"][0]["definition"] == "space|mooring");
            assert(j["entries"][0]["translation"] == "причал");
            assert(j["entries"][1]["definition"] == "space");
            assert(j["entries"][1]["translation"] == "mooring|причал");
        }
        // dock: distinct translations preserved.
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"dock","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r.status == 200);
            const auto j = Json::parse(r.body);
            assert(j["entries"].size() == 2);
        }
        // wharf: exact duplicate still collapsed to 1 entry ("found").
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"wharf","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r.status == 200);
            const auto j = Json::parse(r.body);
            assert(j["status"] == "found");
            assert(j["entries"].size() == 1);
        }
    }

    gw.stop();
    server.join();
}

void test_s157_response_byte_cap_enforced_including_first_row() {
    const std::string tok = "s157-byte-cap-token-0123456789abcdef";
    TempDir dir("holos_dict_s157_cap");
    {
        std::ofstream out(dir.path / "en_uk.hdict");
        out << "# id: s157-en-uk\n# name: S157 EN-UK\n# source_lang: en\n# target_lang: uk\n";
        // 1. Single entry with 131,072-byte definition -> exceeds 128 KiB once envelope is included.
        out << "quay\tquay\tnoun\t" << std::string(131072, 'a') << "\tпричал\t\n";
        // 2. Entry with 65,536-byte translation -> doubled across top-level translation + entries[0].translation.
        out << "berth\tberth\tnoun\tdock\t" << std::string(65536, 'b') << "\t\n";
        // 3. Multi-entry: row 0 fits, row 1 exceeds 128 KiB -> offset=0 returns row 0, offset=1 returns 422.
        out << "pier\tpier\tnoun\tShort pier definition.\tпірс\t\n";
        out << "pier\tpier\tnoun\t" << std::string(131072, 'c') << "\tпристань\t\n";
        // 4. JSON escaping expansion: 70,000 '"' chars -> 140,000 serialized bytes.
        out << "quote\tquote\tnoun\t" << std::string(70000, '"') << "\tцитата\t\n";
        // 5. Control: 10 KiB definition fits comfortably under 128 KiB.
        out << "harbor\tharbor\tnoun\t" << std::string(10240, 'h') << "\tгавань\t\n";
    }

    auto engine = std::make_shared<DummyEngine>();
    holos::AudioAddonEngines addons;
    addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
    holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
    std::thread server([&] { gw.serve(); });

    for (const std::string& mode : {"lookup", "translate"}) {
        for (const std::string& word : {"quay", "berth", "quote"}) {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":")" + word + R"(","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r.status == 422);
            assert(r.body.size() <= holos::max_dictionary_response_bytes);
            const auto j = Json::parse(r.body);
            assert(j["error"] == "dictionary_response_too_large");
            assert(j["max_response_bytes"] == holos::max_dictionary_response_bytes);
            assert(j["external_transfer"] == false);
        }

        // pier offset=0 returns 200 with row 0 only (truncated=true, <= 128 KiB).
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"pier","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","offset":0,"allow_external_transfer":false})");
            assert(r.status == 200);
            assert(r.body.size() <= holos::max_dictionary_response_bytes);
            const auto j = Json::parse(r.body);
            assert(j["returned_matches"] == 1);
            assert(j["total_matches"] == 2);
            assert(j["truncated"] == true);
            assert(j["entries"].size() == 1);
            assert(j["entries"][0]["definition"] == "Short pier definition.");
        }
        // pier offset=1 lands on oversized row -> bounded 422 dictionary_response_too_large.
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"pier","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","offset":1,"allow_external_transfer":false})");
            assert(r.status == 422);
            assert(r.body.size() <= holos::max_dictionary_response_bytes);
            const auto j = Json::parse(r.body);
            assert(j["error"] == "dictionary_response_too_large");
        }
        // harbor control: 10 KiB row returns 200 found.
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"harbor","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r.status == 200);
            assert(r.body.size() <= holos::max_dictionary_response_bytes);
            const auto j = Json::parse(r.body);
            assert(j["status"] == "found");
            assert(j["entries"].size() == 1);
            assert(j["translation"] == "гавань");
        }
        // Miss control remains 200 not_found (distinct from 422 dictionary_response_too_large).
        {
            const auto r = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok,
                R"({"text":"missingword","source_lang":"en","target_lang":"uk","mode":")" + mode + R"(","allow_external_transfer":false})");
            assert(r.status == 200);
            const auto j = Json::parse(r.body);
            assert(j["status"] == "not_found");
        }
    }

    gw.stop();
    server.join();
}

void test_s181_dictionary_truncated_pagination() {
    const std::string tok = "s181-truncated-token-0123456789abcdef";

    // 1. Five ordered hits for both Lookup and Translate across offsets 0/10, 0/2, 2/2, 4/2, 5/2, 9/2.
    {
        TempDir dir("holos_dict_s181");
        {
            std::ofstream out(dir.path / "en_uk.hdict");
            out << "# id: s181-en-uk\n# name: S181 EN-UK\n# source_lang: en\n# target_lang: uk\n";
            for (int i = 1; i <= 5; ++i) {
                out << "open\topen\tverb\tSense " << i << "\tвідкривати_" << i << "\n";
            }
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        const struct Case {
            std::size_t offset;
            std::size_t limit;
            std::size_t expected_returned;
            bool expected_truncated;
        } cases[] = {
            {0, 10, 5, false},
            {0, 2, 2, true},
            {2, 2, 2, true},
            {4, 2, 1, false},
            {5, 2, 0, false},
            {9, 2, 0, false},
        };

        for (const std::string mode : {"lookup", "translate"}) {
            std::vector<std::string> full_order;
            for (const auto& c : cases) {
                const Json body{
                    {"text", "open"},
                    {"source_lang", "en"},
                    {"target_lang", "uk"},
                    {"mode", mode},
                    {"offset", c.offset},
                    {"limit", c.limit},
                };
                const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok, body.dump());
                assert(res.status == 200);
                assert(res.body.size() <= holos::max_dictionary_response_bytes);
                const auto j = Json::parse(res.body);
                assert(j["total_matches"] == 5);
                assert(j["returned_matches"] == c.expected_returned);
                assert(j["entries"].size() == c.expected_returned);
                assert(j["truncated"] == c.expected_truncated);
                if (c.offset == 0 && c.limit == 10) {
                    for (const auto& e : j["entries"]) {
                        full_order.push_back(e["translation"].get<std::string>());
                    }
                    assert(full_order.size() == 5);
                } else {
                    for (std::size_t i = 0; i < c.expected_returned; ++i) {
                        assert(j["entries"][i]["translation"] == full_order[c.offset + i]);
                    }
                }
            }
        }

        gw.stop();
        server.join();
    }

    // 2. Byte-budget shortened nonfinal page still sets truncated=true and continues cleanly without duplicates.
    {
        TempDir dir("holos_dict_s181_bytes");
        const std::string long_def(40 * 1024, 'd');
        {
            std::ofstream out(dir.path / "en_uk_bytes.hdict");
            out << "# id: s181-bytes\n# name: S181 Bytes\n# source_lang: en\n# target_lang: uk\n";
            for (int i = 1; i <= 5; ++i) {
                out << "wide\twide\tadj\t" << long_def << "_" << i << "\tширокий_" << i << "\n";
            }
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        for (const std::string mode : {"lookup", "translate"}) {
            std::size_t offset = 0;
            std::vector<std::string> seen;
            int pages = 0;
            while (true) {
                ++pages;
                assert(pages <= 5);
                const Json body{
                    {"text", "wide"},
                    {"source_lang", "en"},
                    {"target_lang", "uk"},
                    {"mode", mode},
                    {"offset", offset},
                    {"limit", 5},
                };
                const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok, body.dump());
                assert(res.status == 200);
                assert(res.body.size() <= holos::max_dictionary_response_bytes);
                const auto j = Json::parse(res.body);
                assert(j["total_matches"] == 5);
                const std::size_t ret = j["returned_matches"].get<std::size_t>();
                assert(ret >= 1 && ret <= 5 - offset);
                const bool more = (offset + ret) < 5;
                assert(j["truncated"] == more);
                for (const auto& e : j["entries"]) {
                    const std::string tr = e["translation"].get<std::string>();
                    assert(std::find(seen.begin(), seen.end(), tr) == seen.end());
                    seen.push_back(tr);
                }
                offset += ret;
                if (!j["truncated"].get<bool>()) break;
            }
            assert(pages >= 2);
            assert(seen.size() == 5);
            assert(offset == 5);
        }

        gw.stop();
        server.join();
    }
}

void test_s189_english_ied_verbs_before_generic_ed() {
    const std::string tok = "s189-ied-token-0123456789abcdef0";

    // 1. Pack with study, try (no trie), plus died/tied/dy/ty controls, plural, and non-English controls.
    {
        TempDir dir("holos_dict_s189_no_trie");
        {
            std::ofstream out(dir.path / "en_uk.hdict");
            out << "# id: s189-en-uk\n# name: S189 EN-UK\n# source_lang: en\n# target_lang: uk\n";
            out << "study\tstudy\tverb\tLearn\tвивчати\n";
            out << "try\ttry\tverb\tAttempt\tспробувати\n";
            out << "die\tdie\tverb\tPerish\tпомирати\n";
            out << "dy\tdy\tnoun\tFake dy\tфейк_dy\n";
            out << "tie\ttie\tverb\tFasten\tзав'язати\n";
            out << "ty\tty\tnoun\tFake ty\tфейк_ty\n";
            out << "dog\tdog\tnoun\tCanine\tсобака\n";
        }
        {
            std::ofstream out(dir.path / "es_uk.hdict");
            out << "# id: s189-es-uk\n# name: S189 ES-UK\n# source_lang: es\n# target_lang: uk\n";
            out << "varied\tvaried\tadj\tSpanish test\tісп_точне\n";
            out << "vary\tvary\tverb\tShould not fire for es\tісп_неправильно\n";
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        for (const std::string mode : {"lookup", "translate"}) {
            auto query = [&](const std::string& text, const std::string& src = "en") {
                const Json body{
                    {"text", text}, {"source_lang", src}, {"target_lang", "uk"},
                    {"mode", mode}, {"allow_external_transfer", false},
                };
                const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok, body.dump());
                assert(res.status == 200);
                return Json::parse(res.body);
            };

            const auto studied = query("studied");
            assert(studied["status"] == "found");
            assert(studied["entries"].size() == 1);
            assert(studied["entries"][0]["lemma"] == "study");
            assert(studied["translation"] == "вивчати");

            const auto tried = query("tried");
            assert(tried["status"] == "found");
            assert(tried["entries"].size() == 1);
            assert(tried["entries"][0]["lemma"] == "try");
            assert(tried["translation"] == "спробувати");

            const auto studies = query("studies");
            assert(studies["status"] == "found");
            assert(studies["entries"][0]["lemma"] == "study");
            assert(studies["translation"] == "вивчати");

            const auto dogs = query("dogs");
            assert(dogs["status"] == "found");
            assert(dogs["entries"][0]["lemma"] == "dog");

            // Short 4-letter forms died/tied must NOT map to unrelated dy/ty.
            const auto died = query("died");
            assert(died["status"] == "not_found");
            const auto tied = query("tied");
            assert(tied["status"] == "not_found");

            // Non-English source must not run English -ied -> -y rule.
            const auto es_exact = query("varied", "es");
            assert(es_exact["status"] == "found");
            assert(es_exact["entries"].size() == 1);
            assert(es_exact["entries"][0]["translation"] == "ісп_точне");
        }

        gw.stop();
        server.join();
    }

    // 2. Pack with BOTH try and trie: try ranks first and trie is retained as alternative;
    //    exact inflected entry retains priority over -ied -> -y.
    {
        TempDir dir("holos_dict_s189_with_trie");
        {
            std::ofstream out(dir.path / "en_uk.hdict");
            out << "# id: s189-trie\n# name: S189 Trie\n# source_lang: en\n# target_lang: uk\n";
            out << "try\ttry\tverb\tAttempt\tспробувати\n";
            out << "trie\ttrie\tnoun\tPrefix tree\tпрефіксне дерево\n";
            out << "study\tstudy\tverb\tLearn\tвивчати\n";
            out << "studied\tstudied\tadj\tDeliberate\tпродуманий\n";
        }
        auto engine = std::make_shared<DummyEngine>();
        holos::AudioAddonEngines addons;
        addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
        holos::Gateway gw("127.0.0.1", 0, tok, engine, {}, {}, addons);
        std::thread server([&] { gw.serve(); });

        for (const std::string mode : {"lookup", "translate"}) {
            auto query = [&](const std::string& text) {
                const Json body{
                    {"text", text}, {"source_lang", "en"}, {"target_lang", "uk"},
                    {"mode", mode}, {"allow_external_transfer", false},
                };
                const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", tok, body.dump());
                assert(res.status == 200);
                return Json::parse(res.body);
            };

            const auto tried = query("tried");
            assert(tried["status"] == "ambiguous");
            assert(tried["entries"].size() == 2);
            assert(tried["entries"][0]["lemma"] == "try");
            assert(tried["entries"][0]["translation"] == "спробувати");
            assert(tried["entries"][1]["lemma"] == "trie");
            assert(tried["entries"][1]["translation"] == "префіксне дерево");
            assert(tried["translation"] == "спробувати");

            const auto studied = query("studied");
            assert(studied["entries"].size() == 2);
            assert(studied["entries"][0]["lemma"] == "studied");
            assert(studied["entries"][0]["translation"] == "продуманий");
            assert(studied["entries"][1]["lemma"] == "study");
            assert(studied["translation"] == "продуманий");
        }

        gw.stop();
        server.join();
    }
}


void test_s197_s198_s200_wave2_dictionary_contracts() {
    namespace fs = std::filesystem;
    const auto base = fs::temp_directory_path() / ("holos_dict_w2_" + std::to_string(getpid()));
    fs::remove_all(base);
    fs::create_directories(base);

    auto do_lookup = [](const holos::DictionaryService& svc,
                        const std::string& text,
                        const std::string& src,
                        const std::string& dst,
                        const std::string& mode) {
        holos::DictionaryLookupRequest req;
        req.text = text;
        req.source_lang = src;
        req.target_lang = dst;
        req.mode = mode;
        return svc.lookup(req);
    };

    // S198: UTF-8 BOM before first # source_lang header with CRLF
    {
        const auto d_plain = base / "s198_plain";
        const auto d_bom = base / "s198_bom";
        fs::create_directories(d_plain);
        fs::create_directories(d_bom);
        const std::string body =
            "# source_lang: en\r\n"
            "# target_lang: uk\r\n"
            "# id: books\r\n"
            "breakwater\tbreakwater\tnoun\tCoastal barrier\tхвилелом\r\n";
        {
            std::ofstream out(d_plain / "test.hdict", std::ios::binary);
            out << body;
        }
        {
            std::ofstream out(d_bom / "test.hdict", std::ios::binary);
            out << "\xEF\xBB\xBF" << body;
        }
        holos::DictionaryService svc_plain(d_plain);
        holos::DictionaryService svc_bom(d_bom);
        assert(svc_plain.sources().size() == 1 && svc_bom.sources().size() == 1);
        assert(svc_bom.sources()[0].id == "books");
        assert(svc_bom.sources()[0].entry_count == 1);
        assert(svc_bom.language_pairs().size() == svc_plain.language_pairs().size());
        bool has_en_uk = false;
        for (const auto& lp : svc_bom.language_pairs()) {
            if (lp.source == "en" && lp.target == "uk") has_en_uk = true;
        }
        assert(has_en_uk);
        const auto res = do_lookup(svc_bom, "breakwater", "en", "uk", "translate");
        assert(res.status == "found");
        assert(res.translation == "хвилелом");
        assert(res.entries.size() == 1 && res.entries[0].lemma == "breakwater");
    }

    // S197 & S200: Outer single-quoted punctuation + English hoping/hopping/caring ranking
    {
        const auto d_en = base / "s197_s200";
        fs::create_directories(d_en);
        {
            std::ofstream out(d_en / "en_uk.hdict", std::ios::binary);
            out << "# source_lang: en\n# target_lang: uk\n"
                << "book\tbook\tnoun\tprinted work\tкни́га\n"
                << "hop\thop\tverb\tjump\tстрибати\n"
                << "hope\thope\tverb\texpect\tсподіватися\n"
                << "car\tcar\tnoun\tvehicle\tавтомобіль\n"
                << "care\tcare\tverb\tbe concerned\tдбати\n"
                << "read\tread\tverb\tread\tчитати\n"
                << "call\tcall\tverb\tphone\tтелефонувати\n";
        }
        {
            std::ofstream out(d_en / "uk_en.hdict", std::ios::binary);
            out << "# source_lang: uk\n# target_lang: en\n"
                << "замок\tза́мок\tnoun\tcastle\tcastle\n"
                << "замок\tзамо́к\tnoun\tlock\tlock\n"
                << "м'яч\tм'яч\tnoun\tball\tball\n"
                << "книга\tкнига\tnoun\tbook\tbook\n";
        }
        holos::DictionaryService svc(d_en);

        // S197
        for (const std::string& mode : {"translate", "lookup"}) {
            auto r_book = do_lookup(svc, "\xE2\x80\x98" "book.\xE2\x80\x99", "en", "uk", mode);
            assert(r_book.status == "found" && !r_book.entries.empty() && r_book.entries[0].lemma == "book");
            assert(r_book.query == "\xE2\x80\x98" "book.\xE2\x80\x99");

            auto r_lock = do_lookup(svc, "\xE2\x80\x98замо\xCC\x81к!\xE2\x80\x99", "uk", "en", mode);
            assert(!r_lock.entries.empty() && r_lock.entries[0].translation == "lock");

            auto r_castle = do_lookup(svc, "\xE2\x80\x98за\xCC\x81мок!\xE2\x80\x99", "uk", "en", mode);
            assert(!r_castle.entries.empty() && r_castle.entries[0].translation == "castle");

            auto r_ball = do_lookup(svc, "'м\xE2\x80\x99яч!'", "uk", "en", mode);
            assert(r_ball.status == "found" && !r_ball.entries.empty() && r_ball.entries[0].lemma == "м'яч");

            auto r_knyha = do_lookup(svc, "\xE2\x80\x98книга,\xE2\x80\x99", "uk", "en", mode);
            assert(r_knyha.status == "found" && !r_knyha.entries.empty() && r_knyha.entries[0].lemma == "книга");
        }

        // S200
        for (const std::string& mode : {"translate", "lookup"}) {
            for (const std::string& q : {"hoping", "hoped"}) {
                auto r = do_lookup(svc, q, "en", "uk", mode);
                assert(!r.entries.empty() && r.entries[0].lemma == "hope");
                assert(r.translation == "сподіватися");
            }
            for (const std::string& q : {"hopping", "hopped"}) {
                auto r = do_lookup(svc, q, "en", "uk", mode);
                assert(!r.entries.empty() && r.entries[0].lemma == "hop");
                assert(r.translation == "стрибати");
            }
            for (const std::string& q : {"caring", "cared"}) {
                auto r = do_lookup(svc, q, "en", "uk", mode);
                assert(!r.entries.empty() && r.entries[0].lemma == "care");
                assert(r.translation == "дбати");
            }
            auto r_read = do_lookup(svc, "reading", "en", "uk", mode);
            assert(!r_read.entries.empty() && r_read.entries[0].lemma == "read");
            for (const std::string& q : {"calling", "called"}) {
                auto r = do_lookup(svc, q, "en", "uk", mode);
                assert(!r.entries.empty() && r.entries[0].lemma == "call");
            }
        }
    }
    fs::remove_all(base);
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
    test_s119_translate_modes_capability_and_direction_gate();
    test_s120_unicode_canonical_equivalence_over_http();
    test_s121_bounded_lookup_results_over_http();
    test_s133_explicit_stress_before_monolingual_fallback();
    test_s165_single_codepoint_lookup_and_translate();
    test_s172_devanagari_vowel_signs_lookup_and_translate();
    test_s168_split_pack_stressed_homograph_translate();
    test_s169_resolved_source_language_morphology();
    test_s156_structured_entry_dedup_key();
    test_s157_response_byte_cap_enforced_including_first_row();
    test_s181_dictionary_truncated_pagination();
    test_s189_english_ied_verbs_before_generic_ed();
    test_s197_s198_s200_wave2_dictionary_contracts();
    std::cout << "dictionary_service_contract: PASS\n";
    return 0;
}
