#include "holos/gateway.hpp"
#include "json.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using Json = nlohmann::json;

void require(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

struct RecordedCall {
    std::string voice;
    std::string text;
    float speed = 0.0f;
    bool prepared = false;
};

class DeterministicVoiceEngine final : public holos::Engine {
    std::string voice_, recipe_, model_, backend_;
    int rate_;
    int16_t marker_;
    holos::NarrationControlSupport live_support_, offline_support_;
    std::shared_ptr<std::mutex> mu_;
    std::shared_ptr<std::vector<RecordedCall>> calls_;
public:
    DeterministicVoiceEngine(std::string voice, std::string recipe, std::string model,
                             std::string backend, int rate, int16_t marker,
                             holos::NarrationControlSupport live_support,
                             holos::NarrationControlSupport offline_support,
                             std::shared_ptr<std::mutex> mu,
                             std::shared_ptr<std::vector<RecordedCall>> calls)
        : voice_(std::move(voice)), recipe_(std::move(recipe)), model_(std::move(model)),
          backend_(std::move(backend)), rate_(rate), marker_(marker),
          live_support_(live_support), offline_support_(offline_support),
          mu_(std::move(mu)), calls_(std::move(calls)) {}

    std::string_view voice() const noexcept override { return voice_; }
    std::string_view recipe() const noexcept override { return recipe_; }
    std::string_view model_id() const noexcept override { return model_; }
    std::string_view backend() const noexcept override { return backend_; }
    int rate() const noexcept override { return rate_; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view text) const override {
        for (unsigned char c : text) {
            if (c >= '0' && c <= '9') return false;
        }
        return true;
    }
    holos::NarrationControlSupport narration_control_support(bool is_live) const noexcept override {
        return is_live ? live_support_ : offline_support_;
    }

    holos::EngineResult emit_samples(std::string_view text, float speed, bool prepared, holos::PcmSink& sink) {
        if (mu_ && calls_) {
            std::lock_guard lock(*mu_);
            calls_->push_back({voice_, std::string(text), speed, prepared});
        }
        // Deterministic duration inversely proportional to speed so two rates
        // produce visibly different sample counts.
        const std::size_t base_frames = static_cast<std::size_t>(rate_ / 10); // 100ms at 1.0x
        const std::size_t frames = std::max<std::size_t>(
            16, static_cast<std::size_t>(std::llround(static_cast<double>(base_frames) / static_cast<double>(speed))));
        std::vector<std::int16_t> pcm(frames, marker_);
        return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }

    holos::EngineResult synthesize(std::string_view text, float speed, holos::PcmSink& sink) override {
        return emit_samples(text, speed, false, sink);
    }
    holos::EngineResult synthesize_prepared(std::string_view text, float speed, holos::PcmSink& sink) override {
        return emit_samples(text, speed, true, sink);
    }
};

struct HttpResponse {
    int status = 0;
    std::string headers;
    std::string body;

    std::string header(std::string_view name) const {
        std::string needle = "\r\n" + std::string(name) + ":";
        auto lower = [](std::string s) {
            for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            return s;
        };
        const std::string hlow = lower(headers);
        const std::string nlow = lower(needle);
        const auto pos = hlow.find(nlow);
        if (pos == std::string::npos) return {};
        auto start = pos + nlow.size();
        while (start < headers.size() && (headers[start] == ' ' || headers[start] == '\t')) ++start;
        auto end = headers.find("\r\n", start);
        if (end == std::string::npos) end = headers.size();
        return headers.substr(start, end - start);
    }
};

std::string decode_chunked(std::string_view raw) {
    std::string out;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const auto crlf = raw.find("\r\n", pos);
        require(crlf != std::string_view::npos, "chunked size crlf");
        const auto size = std::stoull(std::string(raw.substr(pos, crlf - pos)), nullptr, 16);
        pos = crlf + 2;
        if (size == 0) break;
        require(pos + size + 2 <= raw.size(), "chunked body bounds");
        out.append(raw.substr(pos, size));
        pos += size + 2;
    }
    return out;
}

HttpResponse http_call(std::uint16_t port, std::string_view method, std::string_view path,
                       std::string_view token, std::string_view body = {},
                       std::string_view extra_headers = {}) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect");

    std::string req = std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n"
                      "Host: 127.0.0.1\r\n"
                      "Authorization: Bearer " + std::string(token) + "\r\n";
    req += extra_headers;
    if (!body.empty()) {
        req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req += body;

    const char* p = req.data();
    std::size_t left = req.size();
    while (left > 0) {
        const auto n = ::send(fd, p, left, 0);
        require(n > 0, "send");
        p += n;
        left -= static_cast<std::size_t>(n);
    }

    std::string raw;
    char buf[8192];
    for (;;) {
        const auto n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);

    const auto sep = raw.find("\r\n\r\n");
    require(sep != std::string::npos, "http header sep");
    HttpResponse resp;
    resp.headers = raw.substr(0, sep);
    const auto sp1 = resp.headers.find(' ');
    require(sp1 != std::string::npos, "status line");
    resp.status = std::stoi(resp.headers.substr(sp1 + 1, 3));
    std::string payload = raw.substr(sep + 4);
    if (resp.header("transfer-encoding") == "chunked") {
        resp.body = decode_chunked(payload);
    } else {
        resp.body = std::move(payload);
    }
    return resp;
}

Json wait_ready(std::uint16_t port, std::string_view token, std::string_view job_path) {
    for (int i = 0; i < 200; ++i) {
        auto r = http_call(port, "GET", job_path, token);
        require(r.status == 200, "poll status 200");
        auto j = Json::parse(r.body);
        if (j.at("state") == "ready") return j;
        require(j.at("state") == "queued" || j.at("state") == "rendering", "unexpected job state");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw std::runtime_error("job timed out");
}

} // namespace

int main() {
    const std::string token = "0123456789abcdef0123456789abcdef0123456789abcdef";
    auto mu = std::make_shared<std::mutex>();
    auto calls = std::make_shared<std::vector<RecordedCall>>();

    auto holos_live = std::make_shared<DeterministicVoiceEngine>(
        "holos-uk", "holos-fp32-speaker84-r4", "holos-tts", "ort-cpu", 24000, 1200,
        holos::NarrationControlSupport{true, true}, holos::NarrationControlSupport{true, true}, mu, calls);
    auto holos_off = std::make_shared<DeterministicVoiceEngine>(
        "holos-uk", "holos-fp32-speaker84-r4", "holos-tts", "ort-cpu", 24000, 1200,
        holos::NarrationControlSupport{true, true}, holos::NarrationControlSupport{true, true}, mu, calls);

    auto super_live = std::make_shared<DeterministicVoiceEngine>(
        "supertonic-3-f1", "supertonic-3-f1-uk-5step-prepared-r2", "supertonic-3", "supertonic-3-ort-cpu", 44100, -900,
        holos::NarrationControlSupport{true, true}, holos::NarrationControlSupport{true, true}, mu, calls);
    auto super_off = std::make_shared<DeterministicVoiceEngine>(
        "supertonic-3-f1", "supertonic-3-f1-uk-5step-prepared-r2", "supertonic-3", "supertonic-3-ort-cpu", 44100, -900,
        holos::NarrationControlSupport{true, true}, holos::NarrationControlSupport{true, true}, mu, calls);

    // A restricted voice that only supports `rate` (not `breakMs`) to verify per-voice negotiation.
    auto limited_live = std::make_shared<DeterministicVoiceEngine>(
        "holos-uk-speaker43", "holos-fp32-speaker43-r4", "holos-tts", "ort-cpu", 24000, 500,
        holos::NarrationControlSupport{true, false}, holos::NarrationControlSupport{true, false}, mu, calls);
    auto limited_off = std::make_shared<DeterministicVoiceEngine>(
        "holos-uk-speaker43", "holos-fp32-speaker43-r4", "holos-tts", "ort-cpu", 24000, 500,
        holos::NarrationControlSupport{true, false}, holos::NarrationControlSupport{true, false}, mu, calls);

    holos::AdaptiveEngines adaptive;
    adaptive.live = {super_live, limited_live};
    adaptive.offline = {super_off, limited_off};

    holos::Gateway gw("127.0.0.1", 0, token, holos_live, holos_off, std::move(adaptive));
    std::thread server([&] { gw.serve(); });
    struct StopGuard {
        holos::Gateway& g;
        std::thread& t;
        ~StopGuard() { g.stop(); t.join(); }
    } guard{gw, server};
    const auto port = gw.port();

    // 1. Capabilities advertisement per operation and per voice (including mixedVoiceCatalog).
    {
        auto r = http_call(port, "GET", "/v1/capabilities", token, {}, "X-Holos-Voice-Catalog: mixed-pcm-v1\r\n");
        require(r.status == 200, "caps 200");
        auto caps = Json::parse(r.body);
        const auto& live_nc = caps.at("live").at("narrationControls");
        const auto& off_nc = caps.at("offline").at("narrationControls");
        require(live_nc.at("version") == 1 && live_nc.at("recipe") == "narration-controls-v1", "live nc version/recipe");
        require(live_nc.at("optIn") == true && live_nc.at("source") == "explicit_authored", "live nc optIn/source");
        require(live_nc.at("distinctFromAutomaticEmotion") == true, "distinct from auto emotion");
        require(live_nc.at("operation") == "live" && off_nc.at("operation") == "offline", "operation tag");
        require(live_nc.at("supported") == Json::array({"rate", "breakMs"}), "live supported");
        require(off_nc.at("supported") == Json::array({"rate", "breakMs"}), "offline supported");

        const auto& mixed_live = caps.at("mixedVoiceCatalog").at("live");
        bool saw_holos = false, saw_super = false, saw_limited = false;
        for (const auto& v : mixed_live) {
            const auto id = v.at("voice").get<std::string>();
            if (id == "holos-uk") {
                saw_holos = true;
                require(v.at("narrationControls").at("supported") == Json::array({"rate", "breakMs"}), "mixed holos nc");
            } else if (id == "supertonic-3-f1") {
                saw_super = true;
                require(v.at("narrationControls").at("supported") == Json::array({"rate", "breakMs"}), "mixed super nc");
            } else if (id == "holos-uk-speaker43") {
                saw_limited = true;
                require(v.at("narrationControls").at("supported") == Json::array({"rate"}), "mixed limited nc");
            }
        }
        require(saw_holos && saw_super && saw_limited, "all voices advertised in mixedVoiceCatalog");
    }

    // Fetch mixedVoiceCatalog recipes for subsequent calls.
    auto caps_resp = http_call(port, "GET", "/v1/capabilities", token, {}, "X-Holos-Voice-Catalog: mixed-pcm-v1\r\n");
    auto caps = Json::parse(caps_resp.body);
    std::string holos_m48_recipe, super_m48_recipe, limited_m48_recipe;
    for (const auto& v : caps.at("mixedVoiceCatalog").at("live")) {
        if (v.at("voice") == "holos-uk") holos_m48_recipe = v.at("recipe");
        if (v.at("voice") == "supertonic-3-f1") super_m48_recipe = v.at("recipe");
        if (v.at("voice") == "holos-uk-speaker43") limited_m48_recipe = v.at("recipe");
    }
    std::string holos_off_m48_recipe, super_off_m48_recipe;
    for (const auto& v : caps.at("mixedVoiceCatalog").at("offline")) {
        if (v.at("voice") == "holos-uk") holos_off_m48_recipe = v.at("recipe");
        if (v.at("voice") == "supertonic-3-f1") super_off_m48_recipe = v.at("recipe");
    }
    const std::string mixed_off_recipe = caps.at("mixedVoiceCatalog").at("offlineRecipe");

    // 2. Unsupported / invalid controls return clear 400 errors.
    const auto invalid_versions = Json::array({2, 4294967297LL, -4294967295LL, 1.0, true});
    {
        auto r1 = http_call(port, "POST", "/v1/synthesize", token, Json{
            {"text", "Привіт!"}, {"narrationControlsVersion", 1}, {"narrationControl", {{"emphasis", "strong"}}}
        }.dump());
        require(r1.status == 400 && Json::parse(r1.body).at("error") == "unsupported_narration_control", "unknown control 400");

        // Key colliding with top-level key name ("voice") inside narrationControl must still return 400 unsupported_narration_control.
        auto r_col = http_call(port, "POST", "/v1/synthesize", token, Json{
            {"text", "Привіт!"}, {"voice", "holos-uk"}, {"narrationControlsVersion", 1},
            {"narrationControl", {{"voice", "other"}}}
        }.dump());
        require(r_col.status == 400 && Json::parse(r_col.body).at("error") == "unsupported_narration_control", "nested voice key 400");

        // Unavailable control on voice that only supports rate (not breakMs).
        auto r2 = http_call(port, "POST", "/v1/synthesize", token, Json{
            {"text", "Привіт!"}, {"textMode", "reader-prepared-v1"}, {"adaptiveVoiceVersion", 1},
            {"voice", "holos-uk-speaker43"}, {"recipe", limited_m48_recipe},
            {"narrationControlsVersion", 1}, {"narrationControl", {{"breakMs", 200}}}
        }.dump());
        require(r2.status == 400 && Json::parse(r2.body).at("error") == "unsupported_narration_control", "voice-unavailable control 400");

        // Out-of-bounds rate and breakMs.
        auto r3 = http_call(port, "POST", "/v1/synthesize", token, Json{
            {"text", "Привіт!"}, {"narrationControlsVersion", 1}, {"narrationControl", {{"rate", 2.5}}}
        }.dump());
        require(r3.status == 400 && Json::parse(r3.body).at("error") == "invalid_narration_control", "rate oob 400");

        auto r4 = http_call(port, "POST", "/v1/synthesize", token, Json{
            {"text", "Привіт!"}, {"narrationControlsVersion", 1}, {"narrationControl", {{"breakMs", 2500}}}
        }.dump());
        require(r4.status == 400 && Json::parse(r4.body).at("error") == "invalid_narration_control", "breakMs oob 400");

        calls->clear();
        for (const auto& version : invalid_versions) {
            auto r5 = http_call(port, "POST", "/v1/synthesize", token, Json{
                {"text", "Привіт!"}, {"narrationControlsVersion", version}, {"narrationControl", {{"rate", 1.1}}}
            }.dump());
            require(r5.status == 400 && Json::parse(r5.body).at("error") == "unsupported_narration_controls_version",
                    "bad live version 400");
        }
        require(calls->empty(), "invalid live versions never reach synthesis");

        // Missing version when control present.
        auto r6 = http_call(port, "POST", "/v1/synthesize", token, Json{
            {"text", "Привіт!"}, {"narrationControl", {{"rate", 1.1}}}
        }.dump());
        require(r6.status == 400 && Json::parse(r6.body).at("error") == "invalid_narration_control", "missing version 400");
    }

    // 3. Literal text resembling markup is preserved verbatim without interpretation.
    {
        const std::string literal_prep = "<break time=\"slow\"/> <prosody rate=\"fast\">Привіт!</prosody> [rate=slow]";
        calls->clear();
        auto r = http_call(port, "POST", "/v1/synthesize", token, Json{
            {"text", literal_prep}, {"textMode", "reader-prepared-v1"}
        }.dump());
        require(r.status == 200, "literal markup prepared 200");
        require(r.header("x-holos-narration-controls-recipe").empty(), "old client gets no nc header");
        require(calls->size() == 1 && calls->at(0).text == literal_prep && calls->at(0).prepared, "literal prepared text preserved verbatim");

        const std::string literal_raw = "<break time=\"500ms\"/> Привіт!";
        calls->clear();
        auto r_raw = http_call(port, "POST", "/v1/synthesize", token, Json{{"text", literal_raw}}.dump());
        require(r_raw.status == 200, "literal markup raw 200");
        require(r_raw.header("x-holos-narration-controls-recipe").empty(), "old client raw gets no nc header");
        require(calls->size() == 1 && calls->at(0).text == literal_raw && !calls->at(0).prepared, "literal raw text preserved verbatim");
    }

    // 4. Two rates + user speed override + breakMs + Live/Save timeline alignment on mixed Holos + Supertonic (and reverse).
    {
        const std::string t_narrator = "Оповідач спокійно промовив перше речення.";
        const std::string t_system = "Системне повідомлення активувалося миттєво.";

        auto live_seg = [&](const std::string& voice, const std::string& recipe, const std::string& text,
                            double user_speed, const Json& nc) {
            auto r = http_call(port, "POST", "/v1/synthesize", token, Json{
                {"text", text}, {"speed", user_speed}, {"textMode", "reader-prepared-v1"},
                {"adaptiveVoiceVersion", 1}, {"voice", voice}, {"recipe", recipe},
                {"narrationControlsVersion", 1}, {"narrationControl", nc}
            }.dump());
            require(r.status == 200, "mixed live 200");
            return r;
        };

        auto l_h_slow = live_seg("holos-uk", holos_m48_recipe, t_narrator, 1.1, {{"rate", 0.85}, {"breakMs", 300}});
        auto l_s_fast = live_seg("supertonic-3-f1", super_m48_recipe, t_system, 1.1, {{"rate", 1.25}, {"breakMs", 150}});
        auto l_s_slow = live_seg("supertonic-3-f1", super_m48_recipe, t_narrator, 1.1, {{"rate", 0.85}, {"breakMs", 200}});
        auto l_h_fast = live_seg("holos-uk", holos_m48_recipe, t_system, 1.1, {{"rate", 1.25}, {"breakMs", 100}});

        require(l_h_slow.header("x-holos-narration-controls-recipe") == "narration-controls-v1-r850-b300", "slow recipe header");
        require(l_s_fast.header("x-holos-narration-controls-recipe") == "narration-controls-v1-r1250-b150", "fast recipe header");
        require(l_h_slow.body.size() > l_h_fast.body.size(), "slower rate + longer break yields more PCM bytes");

        // Verify trailing break silence is exact zero samples at 48 kHz.
        const std::size_t break_300_bytes = 48000u * 300u / 1000u * 2u;
        require(l_h_slow.body.size() > break_300_bytes, "has speech + break");
        const std::string tail_300 = l_h_slow.body.substr(l_h_slow.body.size() - break_300_bytes);
        require(tail_300 == std::string(break_300_bytes, '\0'), "exact 300ms trailing zero silence at 48kHz");

        // Save Audio with mixed Holos narrator + Supertonic system in Block 2, and reverse in Block 7.
        Json job{
            {"config", {
                {"recipe", mixed_off_recipe}, {"speed", 1.1}, {"textMode", "reader-prepared-v1"},
                {"adaptiveVoiceVersion", 1}, {"narrationControlsVersion", 1},
                {"narrationControlsRecipe", "narration-controls-v1"}
            }},
            {"chapters", Json::array({
                {{"id", 3}, {"blocks", Json::array({
                    {{"id", 2}, {"segments", Json::array({
                        {{"text", t_narrator}, {"voice", "holos-uk"}, {"recipe", holos_off_m48_recipe},
                         {"narrationControl", {{"rate", 0.85}, {"breakMs", 300}}}},
                        {{"text", t_system}, {"voice", "supertonic-3-f1"}, {"recipe", super_off_m48_recipe},
                         {"narrationControl", {{"rate", 1.25}, {"breakMs", 150}}}}
                    })}},
                    {{"id", 7}, {"segments", Json::array({
                        {{"text", t_narrator}, {"voice", "supertonic-3-f1"}, {"recipe", super_off_m48_recipe},
                         {"narrationControl", {{"rate", 0.85}, {"breakMs", 200}}}},
                        {{"text", t_system}, {"voice", "holos-uk"}, {"recipe", holos_off_m48_recipe},
                         {"narrationControl", {{"rate", 1.25}, {"breakMs", 100}}}}
                    })}}
                })}}
            })}
        };

        const std::string key1 = "11111111111111111111111111111111";
        // Invalid versions must not reserve the key for the subsequent valid submission.
        for (const auto& version : invalid_versions) {
            job["config"]["narrationControlsVersion"] = version;
            auto bad = http_call(port, "PUT", "/v1/jobs/" + key1, token, job.dump());
            require(bad.status == 400 && Json::parse(bad.body).at("error") == "unsupported_narration_controls_version",
                    "bad Save version 400");
        }
        job["config"]["narrationControlsVersion"] = 1;
        auto sub1 = http_call(port, "PUT", "/v1/jobs/" + key1, token, job.dump());
        require(sub1.status == 202, "job submit 202");
        auto rec1 = Json::parse(sub1.body);
        require(rec1.at("narrationControlsVersion") == 1, "receipt nc version");
        require(rec1.at("narrationControlsSource") == "explicit_authored", "receipt nc source");
        require(rec1.at("narrationControlsRecipe").get<std::string>().starts_with("narration-controls-v1-"), "receipt nc recipe");

        // Exact retry returns identical receipt.
        auto retry = http_call(port, "PUT", "/v1/jobs/" + key1, token, job.dump());
        require(retry.status == 202 && Json::parse(retry.body) == rec1, "exact retry identical receipt");

        // Changing rate on same key returns 409 conflict.
        Json mutated = job;
        mutated["chapters"][0]["blocks"][0]["segments"][0]["narrationControl"]["rate"] = 1.25;
        auto conflict = http_call(port, "PUT", "/v1/jobs/" + key1, token, mutated.dump());
        require(conflict.status == 409, "mutated control same key -> 409");

        // Submitting mutated rate on a fresh key produces a distinct recipe & plan digest.
        const std::string key2 = "22222222222222222222222222222222";
        auto sub2 = http_call(port, "PUT", "/v1/jobs/" + key2, token, mutated.dump());
        require(sub2.status == 202, "mutated fresh key 202");
        auto rec2 = Json::parse(sub2.body);
        require(rec2.at("narrationControlsRecipe") != rec1.at("narrationControlsRecipe"), "distinct nc recipe");
        require(rec2.at("narrationControlsPlanSha256") != rec1.at("narrationControlsPlanSha256"), "distinct nc plan sha");
        require(rec2.at("requestSha256") != rec1.at("requestSha256"), "distinct request sha");

        // Stale narrationControlsRecipe returns 412.
        Json stale = job;
        stale["config"]["narrationControlsRecipe"] = "narration-controls-v0";
        auto r_stale = http_call(port, "PUT", "/v1/jobs/33333333333333333333333333333333", token, stale.dump());
        require(r_stale.status == 412 && Json::parse(r_stale.body).at("error") == "recipe_changed", "stale nc recipe 412");

        // Unavailable control on offline job returns 400.
        Json bad_off = job;
        bad_off["chapters"][0]["blocks"][0]["segments"][0]["narrationControl"] = {{"whisper", true}};
        auto r_bad = http_call(port, "PUT", "/v1/jobs/44444444444444444444444444444444", token, bad_off.dump());
        require(r_bad.status == 400 && Json::parse(r_bad.body).at("error") == "unsupported_narration_control", "offline bad control 400");

        // Wait for job 1 and verify exact Live/Save PCM & index alignment.
        auto st1 = wait_ready(port, token, "/v1/jobs/" + key1);
        require(st1.at("narrationControlsRecipe") == rec1.at("narrationControlsRecipe"), "status nc recipe matches receipt");
        auto wav = http_call(port, "GET", "/v1/jobs/" + key1 + "/chapters/3/chapter.wav", token);
        auto idx = http_call(port, "GET", "/v1/jobs/" + key1 + "/chapters/3/chapter.wav.idx", token);
        require(wav.status == 200 && idx.status == 200, "download wav and idx");
        const std::string pcm = wav.body.substr(44); // canonical 44-byte WAV header
        const std::string expected_b2 = l_h_slow.body + l_s_fast.body;
        const std::string expected_b7 = l_s_slow.body + l_h_fast.body;
        const std::size_t block_pause_samples = 48000u * 260u / 1000u; // 12480
        const std::size_t b2_samples = expected_b2.size() / 2;
        const std::size_t b7_samples = expected_b7.size() / 2;
        const std::string expected_idx =
            "2\t0\t" + std::to_string(b2_samples) + "\n" +
            "7\t" + std::to_string(b2_samples + block_pause_samples) + "\t" + std::to_string(b7_samples) + "\n";
        require(idx.body == expected_idx, "save index matches live sample coordinates");
        const std::string pause_zero(block_pause_samples * 2, '\0');
        require(pcm == expected_b2 + pause_zero + expected_b7 + pause_zero, "save PCM matches live byte-for-byte");

        http_call(port, "DELETE", "/v1/jobs/" + key1, token);
        http_call(port, "DELETE", "/v1/jobs/" + key2, token);
    }

    // 5. Old-client Save Audio backward compatibility (no narrationControls fields).
    {
        Json legacy{
            {"config", {{"recipe", "holos-fp32-speaker84-r4"}, {"speed", 1.0}, {"textMode", "reader-prepared-v1"}}},
            {"chapters", Json::array({{{"id", 1}, {"blocks", Json::array({{{"id", 1}, {"text", "Звичайний текст."}}})}}})}
        };
        const std::string key = "55555555555555555555555555555555";
        auto sub = http_call(port, "PUT", "/v1/jobs/" + key, token, legacy.dump());
        require(sub.status == 202, "legacy submit 202");
        auto rec = Json::parse(sub.body);
        require(!rec.contains("narrationControlsVersion") && !rec.contains("narrationControlsRecipe"), "legacy receipt omits nc");
        auto st = wait_ready(port, token, "/v1/jobs/" + key);
        require(!st.contains("narrationControlsVersion") && !st.contains("narrationControlsRecipe"), "legacy status omits nc");
        http_call(port, "DELETE", "/v1/jobs/" + key, token);
    }

    std::cout << "narration_controls_contract PASS\n";
    return 0;
}
