#include "holos/gateway.hpp"
#include "holos/recipe_identity.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

struct HttpResponse { int status = 0; std::string headers; std::string body; };

int connect_local(std::uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) throw std::runtime_error("socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd); throw std::runtime_error("connect");
    }
    return fd;
}

void write_all(int fd, std::string_view data) {
    for (std::size_t off = 0; off < data.size(); ) {
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n <= 0) throw std::runtime_error("send");
        off += static_cast<std::size_t>(n);
    }
}

std::string decode_chunked(const std::string& raw) {
    std::string out;
    for (std::size_t pos = 0; pos < raw.size(); ) {
        auto crlf = raw.find("\r\n", pos);
        if (crlf == std::string::npos) break;
        std::size_t len = std::stoul(raw.substr(pos, crlf - pos), nullptr, 16);
        pos = crlf + 2;
        if (len == 0) break;
        out.append(raw, pos, len);
        pos += len + 2;
    }
    return out;
}

HttpResponse send_request(std::uint16_t port, std::string_view method, std::string_view path,
                          std::string_view body = {}, std::string_view auth = {},
                          std::string_view ct = "application/json") {
    int fd = connect_local(port);
    std::string req = std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n"
                      "Host: 127.0.0.1:" + std::to_string(port) + "\r\nConnection: close\r\n";
    if (!auth.empty()) req += "Authorization: " + std::string(auth) + "\r\n";
    if (!body.empty() || method == "POST") {
        req += "Content-Type: " + std::string(ct) + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n"; req += body;
    write_all(fd, req);
    std::string raw; char buf[4096];
    for (ssize_t n; (n = ::recv(fd, buf, sizeof(buf), 0)) > 0; ) raw.append(buf, static_cast<std::size_t>(n));
    ::close(fd);
    auto sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos) throw std::runtime_error("malformed_http_response");
    HttpResponse r; r.headers = raw.substr(0, sep);
    r.status = std::stoi(r.headers.substr(r.headers.find(' ') + 1, 3));
    std::string payload = raw.substr(sep + 4);
    r.body = (r.headers.find("Transfer-Encoding: chunked") != std::string::npos) ? decode_chunked(payload) : std::move(payload);
    return r;
}

class StubEngine final : public holos::Engine {
public:
    StubEngine(std::string v, std::string r, int sr = 24000, int ch = 2, int dms = 0)
        : v_(std::move(v)), r_(std::move(r)), sr_(sr), ch_(ch), dms_(dms) {}
    std::string_view voice() const noexcept override { return v_; }
    std::string_view recipe() const noexcept override { return r_; }
    std::string_view model_id() const noexcept override { return "holos-fp32"; }
    int rate() const noexcept override { return sr_; }
    std::string_view backend() const noexcept override { return "stub-cpu"; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view t) const override { return !t.empty(); }
    holos::EngineResult synthesize_prepared(std::string_view, float, holos::PcmSink& s) override { ++prepared_calls; return emit(s); }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& s) override {
        ++raw_calls; in_flight.store(true, std::memory_order_release);
        auto res = emit(s); in_flight.store(false, std::memory_order_release); return res;
    }
    std::atomic_int raw_calls{0}, prepared_calls{0};
    std::atomic_bool in_flight{false}, observed_cancel{false};
private:
    holos::EngineResult emit(holos::PcmSink& s) {
        std::vector<std::int16_t> samples(960, 1200);
        for (int i = 0; i < ch_; ++i) {
            if (s.cancelled()) { observed_cancel.store(true); return holos::EngineResult::cancelled; }
            if (dms_ > 0) std::this_thread::sleep_for(std::chrono::milliseconds(dms_));
            if (s.cancelled() || !s.send(samples)) { observed_cancel.store(true); return holos::EngineResult::cancelled; }
        }
        return holos::EngineResult::completed;
    }
    std::string v_, r_; int sr_, ch_, dms_;
};
#define CHECK(c) do { if (!(c)) { std::cerr << "FAILED line " << __LINE__ << ": " #c "\n"; return 1; } } while (0)
} // namespace

int main() {
    const std::string token = "c19-test-secret-token-0123456789abcd";
    const std::string auth = "Bearer " + token;

    // 1. Default OFF
    {
        auto eng = std::make_shared<StubEngine>("holos-uk", "holos-fp32-speaker84-r4");
        holos::Gateway gw("127.0.0.1", 0, token, eng);
        std::thread srv([&] { gw.serve(); });
        auto caps = send_request(gw.port(), "GET", "/v1/capabilities", {}, auth);
        CHECK(caps.status == 200 && !nlohmann::json::parse(caps.body).contains("openaiSpeechAdapter"));
        auto r404 = send_request(gw.port(), "POST", "/v1/audio/speech",
                                 R"({"model":"tts-1","voice":"alloy","input":"Привіт"})", auth);
        CHECK(r404.status == 404 && eng->raw_calls.load() == 0);
        gw.stop(); srv.join();
    }

    // 2. Production adaptive and all-voices preset catalogs.
    for (bool all : {false, true}) {
        const auto preset_engine = [](holos::HolosPreset preset) {
            return std::make_shared<StubEngine>(holos::holos_voice_id(preset),
                holos::holos_preset_recipe(preset, "ort-cpu", false, false));
        };
        auto primary = preset_engine(holos::HolosPreset::speaker84);
        holos::AdaptiveEngines adaptive;
        for (auto preset : holos::holos_presets()) {
            if (preset != holos::HolosPreset::speaker84 && (all || preset == holos::HolosPreset::speaker43))
                adaptive.live.push_back(preset_engine(preset));
        }
        holos::AudioAddonEngines addons; addons.openai_speech_adapter = true;
        holos::Gateway gw("127.0.0.1", 0, token, primary, {}, adaptive, addons);
        std::thread srv([&] { gw.serve(); });

        auto no_auth = send_request(gw.port(), "POST", "/v1/audio/speech",
                                    R"({"model":"tts-1","voice":"alloy","input":"Привіт"})");
        CHECK(no_auth.status == 401 && no_auth.headers.find("WWW-Authenticate: Bearer") != std::string::npos);
        auto bad_auth = send_request(gw.port(), "POST", "/v1/audio/speech",
                                     R"({"model":"tts-1","voice":"alloy","input":"Привіт"})", "Bearer wrong");
        CHECK(bad_auth.status == 401 && primary->raw_calls.load() == 0);

        auto caps = send_request(gw.port(), "GET", "/v1/capabilities", {}, auth);
        CHECK(caps.status == 200);
        auto cj = nlohmann::json::parse(caps.body);
        CHECK(cj["openaiSpeechAdapter"]["endpoint"] == "/v1/audio/speech");
        CHECK(cj["openaiSpeechAdapter"]["voiceAliases"]["alloy"] == "holos-uk");
        const auto& adapter = cj.at("openaiSpeechAdapter");
        const auto nova = adapter.at("voiceAliases").at("nova").get<std::string>();
        CHECK(nova == "holos-uk-speaker43");
        const auto& formats = adapter.at("voiceFormats").at(nova);
        CHECK(std::find(formats.begin(), formats.end(), "wav") != formats.end());
        CHECK(std::find(formats.begin(), formats.end(), "pcm") != formats.end());
        for (const auto& format : formats) {
            for (const auto& voice : {std::string("nova"), nova}) {
                const nlohmann::json body{{"model", "tts-1"}, {"voice", voice},
                                          {"input", "Привіт"}, {"response_format", format}};
                const auto response = send_request(gw.port(), "POST", "/v1/audio/speech", body.dump(), auth);
                CHECK(response.status == 200);
                CHECK(response.headers.find("X-Holos-Voice: " + nova) != std::string::npos);
                CHECK(response.headers.find("X-Holos-Recipe: holos-fp32-speaker43-r4") != std::string::npos);
            }
        }

        auto wav = send_request(gw.port(), "POST", "/v1/audio/speech",
                                R"({"model":"tts-1","voice":"alloy","input":"Привіт, світе!"})", auth);
        CHECK(wav.status == 200 && wav.headers.find("Content-Type: audio/wav") != std::string::npos);
        CHECK(wav.body.size() == 44 + 2 * 960 * 2 && wav.body.substr(0, 4) == "RIFF" && wav.body.substr(8, 4) == "WAVE");
        CHECK(primary->raw_calls.load() == 1 && primary->prepared_calls.load() == 0);

        auto pcm = send_request(gw.port(), "POST", "/v1/audio/speech",
                                R"({"model":"holos-tts","voice":"nova","input":"Привіт","response_format":"pcm","speed":1.25})", auth);
        CHECK(pcm.status == 200 && pcm.headers.find("Content-Type: audio/pcm") != std::string::npos);
        CHECK(pcm.headers.find("X-Holos-Voice: " + nova) != std::string::npos && pcm.body.size() == 2 * 960 * 2);

#ifdef HOLOS_OGG_OPUS
        auto opus = send_request(gw.port(), "POST", "/v1/audio/speech",
                                 R"({"model":"tts-1-hd","voice":"holos-uk","input":"Привіт","response_format":"opus"})", auth);
        CHECK(opus.status == 200 && opus.headers.find("Content-Type: audio/ogg; codecs=opus") != std::string::npos);
        CHECK(opus.body.size() > 32 && opus.body.substr(0, 4) == "OggS");
#endif

        CHECK(send_request(gw.port(), "POST", "/v1/audio/speech", R"({"model":"tts-1","voice":"missing","input":"Привіт"})", auth).status == 400);
        CHECK(send_request(gw.port(), "POST", "/v1/audio/speech", R"({"model":"whisper-1","voice":"alloy","input":"Привіт"})", auth).status == 400);
        CHECK(send_request(gw.port(), "POST", "/v1/audio/speech", R"({"model":"tts-1","voice":"alloy","input":"Привіт","response_format":"mp3"})", auth).status == 400);
        CHECK(send_request(gw.port(), "POST", "/v1/audio/speech", R"({"model":"tts-1","voice":"alloy","input":"Привіт","speed":4.0})", auth).status == 400);
        CHECK(send_request(gw.port(), "POST", "/v1/audio/speech", R"({"model":"tts-1","voice":"alloy","input":"Привіт","extra":1})", auth).status == 400);

        auto native = send_request(gw.port(), "POST", "/v1/synthesize", R"({"text":"Привіт","speed":1.0})", auth);
        CHECK(native.status == 200 && native.body.size() == 2 * 960 * 2);
        gw.stop(); srv.join();
    }

    // 3. Concurrency & cancellation
    {
        auto slow = std::make_shared<StubEngine>("holos-uk", "holos-fp32-speaker84-r4", 24000, 10, 40);
        holos::AudioAddonEngines addons; addons.openai_speech_adapter = true;
        holos::Gateway gw("127.0.0.1", 0, token, slow, {}, {}, addons);
        std::thread srv([&] { gw.serve(); });

        HttpResponse r1;
        std::thread t1([&] {
            r1 = send_request(gw.port(), "POST", "/v1/audio/speech",
                              R"({"model":"tts-1","voice":"alloy","input":"Повільний запит","response_format":"pcm"})", auth);
        });
        while (!slow->in_flight.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        auto r2 = send_request(gw.port(), "POST", "/v1/audio/speech", R"({"model":"tts-1","voice":"alloy","input":"Другий запит"})", auth);
        CHECK(r2.status == 503 && r2.headers.find("Retry-After: 1") != std::string::npos);
        t1.join();
        CHECK(r1.status == 200);

        slow->observed_cancel.store(false);
        int fd = connect_local(gw.port());
        std::string payload = R"({"model":"tts-1","voice":"alloy","input":"Скасований запит","response_format":"pcm"})";
        std::string req = "POST /v1/audio/speech HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(gw.port()) +
                          "\r\nAuthorization: " + auth + "\r\nContent-Type: application/json\r\n"
                          "Content-Length: " + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload;
        write_all(fd, req);
        while (!slow->in_flight.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ::close(fd);
        for (int i = 0; i < 200 && slow->in_flight.load(std::memory_order_acquire); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(!slow->in_flight.load() && slow->observed_cancel.load());

        auto r3 = send_request(gw.port(), "POST", "/v1/audio/speech", R"({"model":"tts-1","voice":"alloy","input":"Після скасування","response_format":"wav"})", auth);
        CHECK(r3.status == 200 && r3.body.substr(0, 4) == "RIFF");
        gw.stop(); srv.join();
    }


    // S89: Mixed-rate catalog (24 kHz primary + 44.1 kHz alternate) advertises per-voice voiceFormats and conservative responseFormats
    {
        class RateEngine final : public holos::Engine {
            int rate_;
            std::string voice_;
        public:
            RateEngine(int r, std::string v) : rate_(r), voice_(std::move(v)) {}
            std::string_view backend() const noexcept override { return "test"; }
            std::string_view model_id() const noexcept override { return "test-model"; }
            bool supports_prepared_text() const noexcept override { return true; }
            std::string_view voice() const noexcept override { return voice_; }
            std::string_view recipe() const noexcept override { return voice_; }
            int rate() const noexcept override { return rate_; }
            holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
                std::array<std::int16_t, 480> pcm{};
                return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
            }
        };
        auto primary24 = std::make_shared<RateEngine>(24000, "holos-uk-f1");
        auto alt441 = std::make_shared<RateEngine>(44100, "supertonic-3-f1");
        holos::AudioAddonEngines mixed_addons;
        mixed_addons.openai_speech_adapter = true;
        holos::AdaptiveEngines mixed_adapt; mixed_adapt.live = {alt441}; holos::Gateway mixed_gw("127.0.0.1", 0, token, primary24, {}, std::move(mixed_adapt), std::move(mixed_addons));
        std::thread mixed_worker([&] { mixed_gw.serve(); });
        auto rc = send_request(mixed_gw.port(), "GET", "/v1/capabilities", "", auth);
        CHECK(rc.status == 200);
        const auto cap = nlohmann::json::parse(rc.body).at("openaiSpeechAdapter");
        CHECK(!cap.at("voiceAliases").contains("nova"));
        CHECK(cap.at("voiceAliases").at("alloy") == "holos-uk-f1");
        const auto missing = send_request(mixed_gw.port(), "POST", "/v1/audio/speech",
            R"({"model":"tts-1","voice":"nova","input":"Привіт"})", auth);
        CHECK(missing.status == 400 && nlohmann::json::parse(missing.body).at("error") == "unknown_voice");
        const auto alloy = send_request(mixed_gw.port(), "POST", "/v1/audio/speech",
            R"({"model":"tts-1","voice":"alloy","input":"Привіт"})", auth);
        CHECK(alloy.status == 200 && alloy.headers.find("X-Holos-Voice: holos-uk-f1") != std::string::npos);
        const auto& flat = cap.at("responseFormats");
        CHECK(std::find(flat.begin(), flat.end(), "opus") == flat.end());
        const auto& vf = cap.at("voiceFormats");
        const auto& vf_alt = vf.at("supertonic-3-f1");
        CHECK(std::find(vf_alt.begin(), vf_alt.end(), "opus") == vf_alt.end());
#ifdef HOLOS_OGG_OPUS
        const auto& vf_prim = vf.at("holos-uk-f1");
        CHECK(std::find(vf_prim.begin(), vf_prim.end(), "opus") != vf_prim.end());
        auto ro_ok = send_request(mixed_gw.port(), "POST", "/v1/audio/speech",
            R"({"model":"tts-1","voice":"holos-uk-f1","input":"Привіт","response_format":"opus"})", auth);
        CHECK(ro_ok.status == 200);
        auto ro_bad = send_request(mixed_gw.port(), "POST", "/v1/audio/speech",
            R"({"model":"tts-1","voice":"supertonic-3-f1","input":"Привіт","response_format":"opus"})", auth);
        CHECK(ro_bad.status == 400);
#endif
        mixed_gw.stop();
        mixed_worker.join();
    }

    std::cout << "openai_speech_adapter_contract: ALL_PASSED\n";
    return 0;
}
