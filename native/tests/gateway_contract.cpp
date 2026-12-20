#include "frontend.hpp"
#include "holos/gateway.hpp"
#include "holos/supertonic.hpp"
#include "timing_contract.hpp"
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#ifdef HOLOS_OGG_OPUS
#include <ogg/ogg.h>
#include <opus/opus.h>
#endif
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <sys/stat.h>
#include <filesystem>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
namespace {
constexpr std::string_view key = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
void require(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error(std::string(reason));
}

class Fake final : public holos::Engine {
public:
    enum Mode { normal, before, after, fail_late, fail_early };
    std::atomic<Mode> mode = normal;
    std::atomic_int entered = 0, cancelled = 0;
    std::string_view backend() const noexcept override { return "onnx-test"; }
    holos::EngineResult synthesize(std::string_view text, float speed, holos::PcmSink& sink) override {
        if (mode == fail_early) throw std::runtime_error(std::string(text));
        if (text == "no speech") return holos::EngineResult::completed;
        if (text == "test speed" && speed != 1.2f) return holos::EngineResult::failed;
        if (mode != before && !sink.send(std::array<std::int16_t, 2>{1, -2}))
            return holos::EngineResult::cancelled;
        ++entered;
        auto deadline = std::chrono::steady_clock::now() + 3s;
        while (mode == before || mode == after) {
            if (sink.cancelled()) {
                ++cancelled;
                return holos::EngineResult::cancelled;
            }
            if (std::chrono::steady_clock::now() >= deadline) return holos::EngineResult::failed;
            std::this_thread::sleep_for(2ms);
        }
        if (mode == fail_late) throw std::runtime_error(std::string(text));
        return sink.send(std::array<std::int16_t, 1>{3})
            ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

struct Server {
    std::shared_ptr<Fake> engine = std::make_shared<Fake>();
    holos::Gateway gateway;
    std::thread worker;
    explicit Server(std::string_view token = key)
        : gateway("127.0.0.1", 0, token, engine), worker([this] { gateway.serve(); }) {}
    ~Server() {
        gateway.stop();
        worker.join();
    }
};

class Client {
public:
    Client(std::uint16_t port, std::string_view request) {
        fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        require(fd >= 0, "socket");
        timeval timeout{3, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect");
        while (!request.empty()) {
            auto size = ::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
            require(size > 0, "send");
            request.remove_prefix(static_cast<std::size_t>(size));
        }
    }
    ~Client() { close(); }
    void close() { if (fd >= 0) ::close(std::exchange(fd, -1)); }
    std::string rest() {
        std::string result = std::move(pending);
        std::array<char, 4096> buf{};
        for (;;) {
            auto size = ::recv(fd, buf.data(), buf.size(), 0);
            if (size == 0 || (size < 0 && errno == ECONNRESET)) break;
            require(size > 0, "read until eof");
            result.append(buf.data(), static_cast<std::size_t>(size));
        }
        return result;
    }
    std::string until(std::string_view end) {
        std::array<char, 4096> buf{};
        while (pending.find(end) == std::string::npos) {
            auto size = ::recv(fd, buf.data(), buf.size(), 0);
            require(size > 0, "read until marker");
            pending.append(buf.data(), static_cast<std::size_t>(size));
        }
        const auto marker_end = pending.find(end) + end.size();
        auto result = pending.substr(0, marker_end);
        pending.erase(0, marker_end);
        return result;
    }
private:
    int fd = -1;
    std::string pending;
};

std::string req(std::string_view path, std::string_view body = "", std::string_view key_value = key,
                std::string_view extra = "", std::string_view host = "localhost") {
    const bool post = path == "/v1/synthesize" || !body.empty();
    std::string result = post ? "POST " : "GET ";
    result += path;
    result += " HTTP/1.1\r\nHost: ";
    result += host;
    if (!key_value.empty()) result += "\r\nAuthorization: Bearer " + std::string(key_value);
    if (post)
        result += "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size());
    result += "\r\n";
    result += extra;
    result += "\r\n";
    result += body;
    return result;
}

std::string call(const Server& server, std::string request) {
    return Client(server.gateway.port(), request).rest();
}
void status(std::string_view response, int status) {
    require(response.starts_with("HTTP/1.1 " + std::to_string(status)),
            "unexpected status: " + std::string(response.substr(0, response.find("\r\n"))));
}
void counter(const std::atomic_int& variable, int value) {
    auto deadline = std::chrono::steady_clock::now() + 3s;
    while (variable.load() < value && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(2ms);
    require(variable.load() >= value, "worker handshake timeout");
}

void run_contract() {
    auto engine = std::make_shared<Fake>();
    bool rejected = false;
    try { holos::Gateway never("0.0.0.0", 0, "", engine); }
    catch (const std::invalid_argument&) { rejected = true; }
    require(rejected, "public bind without token");
    Server server;
    auto ready = call(server, req("/healthz", "", ""));
    status(ready, 200);
    require(ready.find("\"backend\":\"onnx-test\"") != std::string::npos, "backend readiness");
    auto voices = call(server, req("/v1/voices"));
    status(voices, 200);
    require(voices.find("\"format\":\"pcm_s16le\"") != std::string::npos, "voice format");
    status(call(server, req("/v1/voices", "", "")), 401);
    status(call(server, req("/v1/voices", "", "wrong")), 401);
    status(call(server, req("/v1/voices", "", key, "Origin: http://localhost\r\n")), 403);
    const auto capabilities = call(server, req("/v1/capabilities"));
    status(capabilities, 200);
    require(capabilities.find("contextualStressPrepared") == std::string::npos, "unconfigured stress advertised");
    require(capabilities.find("emotionPacing") == std::string::npos, "unconfigured emotion advertised");
    const auto stress = call(server, req("/v1/contextual-stress-prepared", "{}"));
    status(stress, 422);
    require(stress.ends_with(R"({"error":"contextual_stress_unavailable"})"), "missing stress error");
    const auto emotion = call(server, req("/v1/emotion-pacing-prepared", "{}"));
    status(emotion, 422);
    require(emotion.ends_with(R"({"error":"emotion_unavailable"})"), "missing emotion error");
    status(call(server, req("/v1/contextual-stress-prepared", "{}", "")), 401);
    status(call(server, req("/v1/emotion-pacing-prepared", "{}", "")), 401);
    {
        Server local("");
        status(call(local, req("/v1/voices", "", "", "", "localhost:8787")), 200);
        status(call(local, req("/v1/voices", "", "", "", "alien.example")), 403);
    }
    for (auto body : {R"({"text":"x","text":"y"})", R"({"text":""})", R"({"text":"x","speed":true})",
                      R"({"text":"x","speed":5})", R"({"text":"x","voice":null})",
                      R"({"text":"x","extra":0})", R"({"text":"\u0000"})", R"({"text":"\ud800"})"}) {
        status(call(server, req("/v1/synthesize", body)), 400);
    }
    status(call(server, req("/v1/synthesize", "{}", key, "Content-Length: 2\r\n")), 400);
    status(call(server, req("/v1/synthesize", "{}", key, "Transfer-Encoding: chunked\r\n")), 400);
    status(call(server, req("/v1/synthesize", "{}", key, "Expect: 100-continue\r\n")), 417);
    status(call(server, req("/v1/synthesize", "{}", key, "Content-Type: text/plain\r\n")), 415);
    status(call(server, req("/v1/synthesize", "{\"text\":\"" + std::string(17000, 'x') + "\"}")), 413);
    status(call(server, req("/v1/synthesize", R"({"text":"no speech"})")), 422);
    auto success = call(server, req("/v1/synthesize", R"({"text":"test speed","speed":1.2})"));
    status(success, 200);
    require(success.find("X-Holos-Audio-Format: pcm_s16le") != std::string::npos, "PCM contract");
    require(success.ends_with(std::string_view("4\r\n\x01\x00\xFE\xFF\r\n2\r\n\x03\x00\r\n0\r\n\r\n", 21)), "PCM little endian and terminal");
    server.engine->mode = Fake::fail_early;
    auto safe = call(server, req("/v1/synthesize", R"({"text":"private snippet"})"));
    status(safe, 500);
    require(safe.find("private snippet") == std::string::npos, "private early exception");
}

void run_connection_admission() {
    Server server;
    std::vector<std::unique_ptr<Client>> idle;
    // No headers: all admission slots remain occupied until the deadline
    // or until we close the sockets.
    for (int i = 0; i < 16; ++i)
        idle.push_back(std::make_unique<Client>(server.gateway.port(), ""));
    const auto response = call(server, req("/healthz", "", ""));
    status(response, 503);
    require(response.find("Retry-After: 1") != std::string::npos, "admission retry header");
    idle.clear();
}

void run_cancellation() {
    Server server;
    server.engine->mode = Fake::before;
    {
        Client client(server.gateway.port(), req("/v1/synthesize", R"({"text":"sample"})"));
        counter(server.engine->entered, 1);
        auto busy = call(server, req("/v1/synthesize", R"({"text":"sample"})"));
        status(busy, 503);
        require(busy.find("Retry-After: 1") != std::string::npos, "busy retry header");
    }
    counter(server.engine->cancelled, 1);

    // Wait for the slot release before second request: the fake counts just
    // before returning through the engine/gateway boundary.
    std::this_thread::sleep_for(10ms);
    server.engine->mode = Fake::after;
    {
        Client client(server.gateway.port(), req("/v1/synthesize", R"({"text":"sample"})"));
        auto head = client.until("\r\n\r\n");
        status(head, 200);
        auto pcm = client.until(std::string_view("\xFE\xFF\r\n", 4));
        require(pcm.starts_with(std::string_view("4\r\n\x01\x00", 5)), "first chunk arrives while synthesis is active");
        counter(server.engine->entered, 2);
    }
    counter(server.engine->cancelled, 2);
    std::this_thread::sleep_for(10ms);
    {
        Client client(server.gateway.port(), req("/v1/synthesize", R"({"text":"private snippet"})"));
        status(client.until("\r\n\r\n"), 200);
        client.until(std::string_view("\xFE\xFF\r\n", 4));
        counter(server.engine->entered, 3);
        server.engine->mode = Fake::fail_late;
        auto truncated = client.rest();
        require(!truncated.ends_with("0\r\n\r\n"), "late failure must not finish chunked stream");
        require(truncated.find("private snippet") == std::string::npos, "private late exception");
    }
}

class DelayedFake final : public holos::Engine {
public:
    std::mutex mu;
    std::condition_variable cv;
    bool hold_first = false;
    bool first_entered = false;
    std::atomic_int pre_pcm_ms = 40;
    std::string_view backend() const noexcept override { return "onnx-test"; }
    holos::EngineResult synthesize(std::string_view text, float, holos::PcmSink& sink) override {
        if (text == "FAIL_THIS_SAVE") return holos::EngineResult::failed;
        if (text == "HOLD_FIRST_SAVE") {
            std::unique_lock lock(mu);
            first_entered = true;
            cv.notify_all();
            if (!cv.wait_for(lock, 5s, [&] { return !hold_first || sink.cancelled(); }))
                return holos::EngineResult::failed;
            if (sink.cancelled()) return holos::EngineResult::cancelled;
        }
        const auto ms = pre_pcm_ms.load();
        for (int elapsed = 0; elapsed < ms; elapsed += 5) {
            if (sink.cancelled()) return holos::EngineResult::cancelled;
            std::this_thread::sleep_for(5ms);
        }
        if (!sink.send(std::array<std::int16_t, 4>{1, 2, 3, 4})) return holos::EngineResult::cancelled;
        return holos::EngineResult::completed;
    }
};

std::string json_body(const std::string& response) {
    const auto sep = response.find("\r\n\r\n");
    require(sep != std::string::npos, "http body separator");
    return response.substr(sep + 4);
}

std::string delete_req(std::string_view path) {
    return "DELETE " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " +
           std::string(key) + "\r\nConnection: close\r\n\r\n";
}

void run_timing_diagnostics() {
    // 1. Disabled by default: endpoint returns 404 and baseline behavior is preserved.
    {
        Server baseline;
        auto disabled = Client(baseline.gateway.port(), req("/v1/diagnostics/timings")).rest();
        status(disabled, 404);
    }

    // 2. Enabled: protected endpoint records Play, cancelled Play, Save, cancelled Save, and Save under load.
    auto live = std::make_shared<Fake>();
    auto offline = std::make_shared<DelayedFake>();
    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    holos::Gateway gateway("127.0.0.1", 0, key, live, offline, {}, std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct Stop {
        holos::Gateway& g;
        std::thread& t;
        ~Stop() { g.stop(); t.join(); }
    } stop{gateway, worker};

    // Auth protection check
    auto unauth = Client(gateway.port(), req("/v1/diagnostics/timings", "", "")).rest();
    status(unauth, 401);

    // Successful Play
    auto play_ok = Client(gateway.port(), req("/v1/synthesize", R"({"text":"SECRET_BOOK_TEXT_99"})")).rest();
    status(play_ok, 200);

    // Cancelled Play
    live->mode = Fake::after;
    {
        Client c(gateway.port(), req("/v1/synthesize", R"({"text":"SECRET_CANCEL_TEXT"})"));
        status(c.until("\r\n\r\n"), 200);
        c.until(std::string_view("\xFE\xFF\r\n", 4));
        counter(live->entered, 2);
    }
    counter(live->cancelled, 1);
    std::this_thread::sleep_for(15ms);
    live->mode = Fake::normal;

    // 3. Lifetime regression: record a failed Save, delete the job (destroying Jobs::Job),
    //    then read /v1/diagnostics/timings and verify the retained outcome is exact.
    const std::string fail_payload = R"({"blocks":[{"id":1,"text":"FAIL_THIS_SAVE"}]})";
    auto sf = Client(gateway.port(), req("/v1/jobs", fail_payload)).rest();
    status(sf, 202);
    auto jf = nlohmann::json::parse(json_body(sf)).at("id").get<std::string>();
    for (int i = 0; i < 200; ++i) {
        auto poll = Client(gateway.port(), req("/v1/jobs/" + jf)).rest();
        status(poll, 200);
        if (nlohmann::json::parse(json_body(poll)).at("state") == "failed") break;
        std::this_thread::sleep_for(5ms);
    }
    status(Client(gateway.port(), delete_req("/v1/jobs/" + jf)).rest(), 202);
    status(Client(gateway.port(), req("/v1/jobs/" + jf)).rest(), 404);
    // Churn heap allocations to expose any dangling view into the deleted Job.
    std::vector<std::string> churn(64, std::string(128, 'X'));
    (void)churn;

    // 4. Deterministic queued-job test: hold Job 1 in worker so Job 2 waits in queue >= 60ms,
    //    and cancel Job 3 while queued (deleting it immediately).
    {
        std::lock_guard lock(offline->mu);
        offline->hold_first = true;
        offline->first_entered = false;
    }
    const std::string hold_payload = R"({"blocks":[{"id":1,"text":"HOLD_FIRST_SAVE"}]})";
    const std::string save_payload = R"({"blocks":[{"id":1,"text":"SECRET_SAVE_TEXT"}]})";
    auto s1 = Client(gateway.port(), req("/v1/jobs", hold_payload)).rest();
    status(s1, 202);
    auto j1 = nlohmann::json::parse(json_body(s1)).at("id").get<std::string>();
    {
        std::unique_lock lock(offline->mu);
        require(offline->cv.wait_for(lock, 2s, [&] { return offline->first_entered; }), "job 1 entered worker");
    }

    auto s2 = Client(gateway.port(), req("/v1/jobs", save_payload)).rest();
    status(s2, 202);
    auto j2 = nlohmann::json::parse(json_body(s2)).at("id").get<std::string>();

    auto s3 = Client(gateway.port(), req("/v1/jobs", save_payload)).rest();
    status(s3, 202);
    auto j3 = nlohmann::json::parse(json_body(s3)).at("id").get<std::string>();
    status(Client(gateway.port(), delete_req("/v1/jobs/" + j3)).rest(), 202);
    status(Client(gateway.port(), req("/v1/jobs/" + j3)).rest(), 404);

    // Keep Job 2 deterministically queued for >= 60ms before releasing Job 1.
    std::this_thread::sleep_for(65ms);
    {
        std::lock_guard lock(offline->mu);
        offline->hold_first = false;
    }
    offline->cv.notify_all();

    // Wait for Job 2 to finish, then delete both Job 1 and Job 2 before reading diagnostics.
    for (int i = 0; i < 200; ++i) {
        auto poll = Client(gateway.port(), req("/v1/jobs/" + j2)).rest();
        status(poll, 200);
        if (nlohmann::json::parse(json_body(poll)).at("state") == "ready") break;
        std::this_thread::sleep_for(10ms);
    }
    status(Client(gateway.port(), delete_req("/v1/jobs/" + j1)).rest(), 202);
    status(Client(gateway.port(), delete_req("/v1/jobs/" + j2)).rest(), 202);

    auto diag_resp = Client(gateway.port(), req("/v1/diagnostics/timings")).rest();
    status(diag_resp, 200);
    const auto raw_diag = json_body(diag_resp);
    // Privacy/sanitization check: no request text, voice IDs, job IDs, or bearer token.
    require(raw_diag.find("SECRET_BOOK_TEXT_99") == std::string::npos, "leaked play text");
    require(raw_diag.find("SECRET_SAVE_TEXT") == std::string::npos, "leaked save text");
    require(raw_diag.find("FAIL_THIS_SAVE") == std::string::npos, "leaked failed save text");
    require(raw_diag.find(std::string(key)) == std::string::npos, "leaked token");
    require(raw_diag.find(jf) == std::string::npos && raw_diag.find(j1) == std::string::npos &&
            raw_diag.find(j2) == std::string::npos && raw_diag.find(j3) == std::string::npos, "leaked job id");

    const auto diag = nlohmann::json::parse(raw_diag);
    require(diag.at("version") == 1, "diag version");
    require(diag.at("clock") == "monotonic_steady_ms", "diag clock");
    require(diag.at("firstPcmScope") == "server_pcm_callback_since_accept", "diag firstPcmScope");
    require(diag.at("synthesisScope") == "play_engine_call_or_save_render_and_publish", "diag synthesisScope");
    const auto& events = diag.at("events");
    require(events.size() == 6, "expected 6 timing events");

    // Event 0: Play completed (explicitly unqueued)
    require(events[0].at("operation") == "play", "event 0 op");
    require(events[0].at("queued") == false, "play must be marked unqueued");
    require(events[0].at("outcome") == "completed", "event 0 outcome");
    require(events[0].at("queueWaitMs").get<double>() == 0.0, "play queueWaitMs");
    require(!events[0].at("serverFirstPcmMs").is_null(), "play serverFirstPcmMs");
    require(events[0].at("pcmFrames").get<std::uint64_t>() == 3, "play pcmFrames");

    // Event 1: Play cancelled
    require(events[1].at("operation") == "play" && events[1].at("outcome") == "cancelled", "event 1 play cancelled");

    // Event 2: Failed Save whose Jobs::Job was deleted before reading diagnostics
    require(events[2].at("operation") == "save", "event 2 op");
    require(events[2].at("queued") == true, "event 2 queued");
    require(events[2].at("outcome") == "failed", "deleted failed save outcome must remain exact");
    require(events[2].at("synthesisStatus") == "failed" && events[2].at("deliveryStatus") == "not_started" &&
            !events[2].contains("failureStage"), "engine failure is not a storage failure");
    require(events[2].at("serverFirstPcmMs").is_null(), "failed save before PCM has null serverFirstPcmMs");

    // Events 3..5: Cancelled queued Save + Job 1 + Job 2
    int save_completed = 0, save_cancelled = 0;
    std::vector<nlohmann::json> completed_saves;
    for (std::size_t i = 3; i < events.size(); ++i) {
        require(events[i].at("operation") == "save", "save op");
        require(events[i].at("queued") == true, "save queued flag");
        const auto outcome = events[i].at("outcome").get<std::string>();
        if (outcome == "cancelled") {
            ++save_cancelled;
            require(events[i].at("synthesisStatus") == "cancelled" &&
                    events[i].at("deliveryStatus") == "not_started" && !events[i].contains("failureStage"),
                    "queued cancellation is not a storage failure");
        } else if (outcome == "completed") {
            ++save_completed;
            completed_saves.push_back(events[i]);
        }
    }
    require(save_completed == 2 && save_cancelled == 1, "save completed/cancelled counts");
    const auto& job1_ev = completed_saves[0];
    const auto& job2_ev = completed_saves[1];
    // Job 1 entered worker immediately; Job 2 waited >= 60ms in queue behind Job 1, then ran >= 35ms synthesis.
    require(job1_ev.at("queueWaitMs").get<double>() < job2_ev.at("queueWaitMs").get<double>(),
            "queued job 2 must have larger queueWaitMs than job 1");
    require(job2_ev.at("queueWaitMs").get<double>() >= 60.0, "deterministic queue wait >= 60ms");
    require(job2_ev.at("synthesisMs").get<double>() >= 35.0, "job 2 synthesisMs >= 35ms");
    // serverFirstPcmMs starts at job creation and includes queueWaitMs + pre-PCM synthesis delay.
    require(job2_ev.at("serverFirstPcmMs").get<double>() >= job2_ev.at("queueWaitMs").get<double>() + 30.0,
            "serverFirstPcmMs must include queueWaitMs plus pre-PCM synthesis");
    require(job2_ev.at("totalMs").get<double>() >=
            job2_ev.at("queueWaitMs").get<double>() + job2_ev.at("synthesisMs").get<double>() - 1.0,
            "totalMs must cover queueWaitMs + synthesisMs");
    require(job2_ev.at("generatedAudioMs").get<double>() > 0.0, "generatedAudioMs positive");
    require(job2_ev.at("addons").is_object(), "event addons object present");

    // Verify cumulative monotonic counters correlate exactly with the 6 events above.
    const auto& counters = diag.at("counters");
    require(counters.at("recordedEvents").get<std::uint64_t>() == 6, "recordedEvents == 6");
    require(counters.at("retainedEvents").get<std::uint64_t>() == 6, "retainedEvents == 6");
    require(counters.at("evictedEvents").get<std::uint64_t>() == 0, "evictedEvents == 0");
    require(counters.at("play").at("total").get<std::uint64_t>() == 2, "play.total == 2");
    require(counters.at("play").at("completed").get<std::uint64_t>() == 1, "play.completed == 1");
    require(counters.at("play").at("cancelled").get<std::uint64_t>() == 1, "play.cancelled == 1");
    require(counters.at("save").at("total").get<std::uint64_t>() == 4, "save.total == 4");
    require(counters.at("save").at("completed").get<std::uint64_t>() == 2, "save.completed == 2");
    require(counters.at("save").at("cancelled").get<std::uint64_t>() == 1, "save.cancelled == 1");
    require(counters.at("save").at("failed").get<std::uint64_t>() == 1, "save.failed == 1");
    require(counters.at("totalPcmFrames").get<std::uint64_t>() > 0, "totalPcmFrames > 0");
    require(counters.at("totalGeneratedAudioMs").get<double>() > 0.0, "totalGeneratedAudioMs > 0");

    // Verify slots and spool runtime state are present and sanitized.
    const auto& slots = diag.at("slots");
    require(slots.at("maxPlay").get<int>() == 1, "slots.maxPlay == 1");
    require(slots.at("maxDownloads").get<std::size_t>() == 2, "slots.maxDownloads == 2");
    require(slots.at("maxSaveJobs").get<std::size_t>() == 4, "slots.maxSaveJobs == 4");
    const auto& spool = diag.at("spool");
    require(spool.at("enabled").get<bool>() == true, "spool.enabled");
    require(spool.at("writable").get<bool>() == true, "spool.writable");
    require(spool.at("activeJobs").get<std::size_t>() == 0, "spool.activeJobs == 0 after deletes");
    require(spool.at("spooledBytes").get<std::uint64_t>() == 0, "spool.spooledBytes == 0 after deletes");
    require(!spool.at("freeBytes").is_null() && !spool.at("capacityBytes").is_null(), "spool capacity reported");
}

class TestJobSpool {
    std::filesystem::path parent_;
    std::optional<std::string> previous_tmp_;
public:
    explicit TestJobSpool(std::string_view prefix) {
        if (auto* previous = std::getenv("TMPDIR")) previous_tmp_ = previous;
        auto pattern = (std::filesystem::temp_directory_path() / (std::string(prefix) + "-XXXXXX")).string();
        require(::mkdtemp(pattern.data()) != nullptr, "create isolated job spool");
        parent_ = pattern;
        if (::setenv("TMPDIR", parent_.c_str(), 1) != 0) {
            std::filesystem::remove(parent_);
            throw std::runtime_error("set isolated TMPDIR");
        }
    }
    ~TestJobSpool() {
        if (previous_tmp_) ::setenv("TMPDIR", previous_tmp_->c_str(), 1);
        else ::unsetenv("TMPDIR");
        std::error_code ec;
        for (auto& entry : std::filesystem::directory_iterator(parent_, ec))
            ::chmod(entry.path().c_str(), 0700);
        std::filesystem::remove_all(parent_, ec);
    }
    std::filesystem::path root() const {
        for (const auto& entry : std::filesystem::directory_iterator(parent_)) {
            if (entry.is_directory() && entry.path().filename().string().starts_with("holos-chapters-"))
                return entry.path();
        }
        throw std::runtime_error("expected isolated holos-chapters spool dir");
    }
};

void run_spool_failure_recovery() {
    TestJobSpool spool("holos-s45-spool-test");

    auto live = std::make_shared<Fake>();
    auto offline = std::make_shared<Fake>();
    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    holos::Gateway gateway("127.0.0.1", 0, key, live, offline, {}, std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct Stop {
        holos::Gateway& g;
        std::thread& t;
        ~Stop() { g.stop(); t.join(); }
    } stop{gateway, worker};

    const auto spool_dir = spool.root();

    const std::string job_body = R"({"blocks":[{"id":1,"text":"Hello"}]})";
    auto put_req = [&](const std::string& path, const std::string& body) {
        return "PUT " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer " + std::string(key) +
               "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
               "\r\nConnection: close\r\n\r\n" + body;
    };

    // Make spool unwritable after startup to reproduce Server #45 deterministically.
    require(chmod(spool_dir.c_str(), 0500) == 0, "chmod 0500 failed");

    // 1) POST /v1/jobs -> structured 503 job_spool_unavailable, no path leak.
    auto r_post = Client(gateway.port(), req("/v1/jobs", job_body)).rest();
    status(r_post, 503);
    auto b_post = json_body(r_post);
    require(nlohmann::json::parse(b_post).at("error") == "job_spool_unavailable", "POST must return job_spool_unavailable");
    require(b_post.find("holos-s45-spool-test") == std::string::npos && b_post.find("holos-chapters") == std::string::npos,
            "POST error must not leak spool path");

    // 2) PUT /v1/jobs/{key} -> structured 503 job_spool_unavailable, no partial reservation.
    const std::string jkey = "abcdef0123456789abcdef0123456789";
    auto r_put_fail = Client(gateway.port(), put_req("/v1/jobs/" + jkey, job_body)).rest();
    status(r_put_fail, 503);
    auto b_put = json_body(r_put_fail);
    require(nlohmann::json::parse(b_put).at("error") == "job_spool_unavailable", "PUT must return job_spool_unavailable");
    require(b_put.find("holos-s45-spool-test") == std::string::npos && b_put.find("holos-chapters") == std::string::npos,
            "PUT error must not leak spool path");

    // Verify no partial job or key reservation exists.
    auto r_lookup = Client(gateway.port(), req("/v1/jobs/" + jkey)).rest();
    status(r_lookup, 404);

    // Verify /v1/diagnostics/timings reports spool.writable == false, spoolUnavailableErrors == 2,
    // and zero spool directory path leakage.
    {
        auto diag_resp = Client(gateway.port(), req("/v1/diagnostics/timings")).rest();
        status(diag_resp, 200);
        const auto diag_raw = json_body(diag_resp);
        require(diag_raw.find("holos-s45-spool-test") == std::string::npos &&
                diag_raw.find("holos-chapters") == std::string::npos,
                "diagnostics must not leak spool path");
        const auto diag = nlohmann::json::parse(diag_raw);
        require(diag.at("spool").at("enabled").get<bool>() == true, "spool enabled");
        require(diag.at("spool").at("writable").get<bool>() == false, "spool writable false while chmod 0500");
        require(diag.at("counters").at("spoolUnavailableErrors").get<std::uint64_t>() == 2,
                "spoolUnavailableErrors == 2");
        require(diag.at("counters").at("save").at("failed").get<std::uint64_t>() == 2,
                "save.failed == 2");
        for (const auto& event : diag.at("events"))
            require(event.at("failureStage") == "spool" && event.at("synthesisStatus") == "not_started" &&
                    event.at("deliveryStatus") == "failed", "spool failure precedes engine entry");
    }

    // 3) Recover spool permissions -> exact same keyed PUT succeeds once and reaches ready.
    require(chmod(spool_dir.c_str(), 0700) == 0, "chmod 0700 failed");
    auto r_put_ok = Client(gateway.port(), put_req("/v1/jobs/" + jkey, job_body)).rest();
    status(r_put_ok, 202);
    bool reached_ready = false;
    for (int i = 0; i < 200; ++i) {
        auto poll = Client(gateway.port(), req("/v1/jobs/" + jkey)).rest();
        status(poll, 200);
        if (nlohmann::json::parse(json_body(poll)).at("state") == "ready") { reached_ready = true; break; }
        std::this_thread::sleep_for(5ms);
    }
    require(reached_ready, "recovered keyed job must reach ready");
    {
        auto diag_resp = Client(gateway.port(), req("/v1/diagnostics/timings")).rest();
        status(diag_resp, 200);
        const auto diag = nlohmann::json::parse(json_body(diag_resp));
        require(diag.at("spool").at("writable").get<bool>() == true, "spool writable restored");
        require(diag.at("spool").at("activeJobs").get<std::size_t>() == 1, "spool activeJobs == 1");
        std::uint64_t retained = 0;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(spool_dir))
            if (entry.is_regular_file()) retained += entry.file_size();
        require(retained > 0 && diag.at("spool").at("spooledBytes") == retained,
                "ready spool matches all published files");
        require(diag.at("counters").at("save").at("completed").get<std::uint64_t>() == 1, "save.completed == 1");
    }
    status(Client(gateway.port(), delete_req("/v1/jobs/" + jkey)).rest(), 202);
}

} // namespace

void run_live_final_write_diagnostics() {
    class FinalWriteRaceEngine final : public holos::Engine {
    public:
        std::mutex mu;
        std::condition_variable cv;
        bool release_complete = false;
        bool sent_pcm = false;
        std::string_view backend() const noexcept override { return "onnx-test"; }
        holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
            if (!sink.send(std::array<std::int16_t, 4>{10, -20, 30, -40}))
                return holos::EngineResult::cancelled;
            {
                std::lock_guard lock(mu);
                sent_pcm = true;
            }
            cv.notify_all();
            std::unique_lock lock(mu);
            cv.wait_for(lock, 3s, [&] { return release_complete; });
            // Return completed after client has already closed its socket so final "0\r\n\r\n" write fails.
            return holos::EngineResult::completed;
        }
    };

    auto live = std::make_shared<FinalWriteRaceEngine>();
    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    holos::Gateway gateway("127.0.0.1", 0, key, live, {}, {}, std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct StopGuard {
        holos::Gateway& gw;
        std::thread& t;
        ~StopGuard() { gw.stop(); t.join(); }
    } guard{gateway, worker};

    {
        Client c(gateway.port(), req("/v1/synthesize", R"({"text":"PRIVATE_PASSAGE_ENDPOINT_SECRET"})"));
        status(c.until("\r\n\r\n"), 200);
        c.until("8\r\n");
        std::unique_lock lock(live->mu);
        require(live->cv.wait_for(lock, 2s, [&] { return live->sent_pcm; }), "engine sent pcm");
        // Drop client connection before engine returns completed so final terminator write fails.
        c.close();
        std::this_thread::sleep_for(15ms);
        live->release_complete = true;
    }
    live->cv.notify_all();

    // Poll /v1/diagnostics/timings until the event is recorded.
    nlohmann::json diag;
    std::string raw;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline) {
        auto resp = Client(gateway.port(), req("/v1/diagnostics/timings")).rest();
        status(resp, 200);
        auto pos = resp.find("\r\n\r\n");
        require(pos != std::string::npos, "diag headers");
        raw = resp.substr(pos + 4);
        diag = nlohmann::json::parse(raw);
        if (!diag.at("events").empty()) break;
        std::this_thread::sleep_for(5ms);
    }
    require(diag.at("events").size() == 1, "expected 1 live delivery_failed event");
    const auto& ev = diag.at("events")[0];
    require(ev.at("operation") == "play", "live delivery_failed op");
    require(ev.at("outcome") == "delivery_failed", "live final-write failure must record delivery_failed");
    require(ev.at("synthesisStatus") == "succeeded", "live final-write failure must record synthesisStatus=succeeded");
    require(ev.at("deliveryStatus") == "failed", "live final-write failure must record deliveryStatus=failed");
    require(ev.at("pcmFrames").get<std::uint64_t>() == 4, "live delivery_failed pcmFrames");

    // Strictly bounded label hygiene: zero user text, token, voice ID, or private endpoint.
    require(raw.find("PRIVATE_PASSAGE_ENDPOINT_SECRET") == std::string::npos, "leaked text");
    require(raw.find(std::string(key)) == std::string::npos, "leaked token");
    require(raw.find("holos-uk") == std::string::npos, "leaked voice id");
    require(raw.find("127.0.0.1") == std::string::npos, "leaked endpoint");
}

void run_slow_delivery_and_stuck_reader() {
    class LargeEngine final : public holos::Engine {
    public:
        std::string_view backend() const noexcept override { return "onnx-test"; }
        holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
            // Emit 4 MB of PCM (2,097,152 int16 samples) in 8192-sample chunks so the
            // resulting chapter.wav exceeds typical loopback socket buffers.
            std::vector<std::int16_t> chunk(8192, 1234);
            for (int i = 0; i < 256; ++i) {
                if (sink.cancelled()) return holos::EngineResult::cancelled;
                if (!sink.send(chunk)) return holos::EngineResult::cancelled;
            }
            return holos::EngineResult::completed;
        }
    };

    auto live = std::make_shared<Fake>();
    auto offline = std::make_shared<LargeEngine>();
    holos::AudioAddonEngines addons;
    addons.io_timeout_ms = 200;
    addons.connection_timeout_ms = 250;
    holos::Gateway gateway("127.0.0.1", 0, key, live, offline, {}, std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct StopGuard {
        holos::Gateway& gw;
        std::thread& t;
        ~StopGuard() { gw.stop(); t.join(); }
    } guard{gateway, worker};

    auto post_job = [&]() {
        const std::string body = R"({"blocks":[{"id":1,"text":"slow download test"}]})";
        auto resp = Client(gateway.port(), req("/v1/jobs", body)).rest();
        status(resp, 202);
        auto pos = resp.find("\r\n\r\n");
        require(pos != std::string::npos, "job post headers");
        return nlohmann::json::parse(resp.substr(pos + 4)).at("id").get<std::string>();
    };
    const auto job_id = post_job();
    const auto poll_deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < poll_deadline) {
        auto resp = Client(gateway.port(), req("/v1/jobs/" + job_id)).rest();
        status(resp, 200);
        auto pos = resp.find("\r\n\r\n");
        auto state = nlohmann::json::parse(resp.substr(pos + 4)).at("state").get<std::string>();
        if (state == "ready") break;
        require(state != "failed" && state != "cancelled", "job failed unexpectedly: " + state);
        std::this_thread::sleep_for(5ms);
    }

    auto open_download_fd = [&](int rcvbuf) {
        int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        require(fd >= 0, "download socket");
        if (rcvbuf > 0) ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        timeval tv{3, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(gateway.port());
        require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "download connect");
        auto request = req("/v1/jobs/" + job_id + "/chapter.wav");
        std::string_view rem(request);
        while (!rem.empty()) {
            auto n = ::send(fd, rem.data(), rem.size(), MSG_NOSIGNAL);
            require(n > 0, "download send");
            rem.remove_prefix(static_cast<std::size_t>(n));
        }
        return fd;
    };

    auto read_headers = [&](int fd, std::string& leftover) -> std::size_t {
        std::string buf;
        std::array<char, 4096> tmp{};
        while (buf.find("\r\n\r\n") == std::string::npos) {
            auto n = ::recv(fd, tmp.data(), tmp.size(), 0);
            require(n > 0, "download header recv");
            buf.append(tmp.data(), static_cast<std::size_t>(n));
        }
        auto end = buf.find("\r\n\r\n");
        auto head = buf.substr(0, end);
        status(head, 200);
        auto cl_pos = head.find("Content-Length: ");
        require(cl_pos != std::string::npos, "download content-length");
        cl_pos += 16;
        auto cl_end = head.find("\r\n", cl_pos);
        auto expected = std::stoull(head.substr(cl_pos, cl_end - cl_pos));
        leftover = buf.substr(end + 4);
        return static_cast<std::size_t>(expected);
    };

    // (a1) Slow continuously-progressing GET exceeding connection_timeout_ms (250ms),
    // with continuous progress well within io_timeout_ms (200ms).
    {
        int fd = open_download_fd(65536);
        std::string leftover;
        const auto start = std::chrono::steady_clock::now();
        const auto expected = read_headers(fd, leftover);
        std::size_t total = leftover.size();
        std::vector<char> chunk(131072);
        int paced_reads = 0;
        for (;;) {
            auto n = ::recv(fd, chunk.data(), chunk.size(), 0);
            if (n == 0) break;
            require(n > 0, "slow download interrupted before eof");
            total += static_cast<std::size_t>(n);
            if (paced_reads < 30) {
                ++paced_reads;
                std::this_thread::sleep_for(12ms);
            }
        }
        ::close(fd);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        require(elapsed_ms > 300, "slow download should exceed connection_timeout_ms (250ms)");
        require(total == expected, "slow download truncated: got " + std::to_string(total) +
                " expected " + std::to_string(expected));
    }

    // (a2) Stuck readers: occupy both download slots, read headers, then stop reading.
    // Server must time them out after io_timeout_ms (~120ms) and free download slots.
    {
        int stuck1 = open_download_fd(4096);
        int stuck2 = open_download_fd(4096);
        std::string l1, l2;
        const auto expected = read_headers(stuck1, l1);
        read_headers(stuck2, l2);
        // Wait for stuck readers to time out (~120ms) and verify a fresh download succeeds.
        const auto recover_deadline = std::chrono::steady_clock::now() + 2s;
        bool recovered = false;
        while (std::chrono::steady_clock::now() < recover_deadline) {
            int fd = open_download_fd(0);
            std::string buf;
            std::array<char, 4096> tmp{};
            auto n = ::recv(fd, tmp.data(), tmp.size(), 0);
            if (n > 0) buf.append(tmp.data(), static_cast<std::size_t>(n));
            if (buf.starts_with("HTTP/1.1 503")) {
                ::close(fd);
                std::this_thread::sleep_for(25ms);
                continue;
            }
            while (buf.find("\r\n\r\n") == std::string::npos) {
                n = ::recv(fd, tmp.data(), tmp.size(), 0);
                require(n > 0, "recovery header recv");
                buf.append(tmp.data(), static_cast<std::size_t>(n));
            }
            auto end = buf.find("\r\n\r\n");
            status(buf.substr(0, end), 200);
            std::size_t got = buf.size() - (end + 4);
            std::array<char, 32768> drain{};
            while ((n = ::recv(fd, drain.data(), drain.size(), 0)) > 0)
                got += static_cast<std::size_t>(n);
            ::close(fd);
            require(got == expected, "recovered download byte count mismatch");
            recovered = true;
            break;
        }
        ::close(stuck1);
        ::close(stuck2);
        require(recovered, "stuck readers never timed out to release download slots");
    }
}

std::string put_req(std::string_view path, std::string_view body, std::string_view key_value = key) {
    std::string result = "PUT ";
    result += path;
    result += " HTTP/1.1\r\nHost: localhost";
    if (!key_value.empty()) result += "\r\nAuthorization: Bearer " + std::string(key_value);
    result += "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
              "\r\nConnection: close\r\n\r\n";
    result += body;
    return result;
}

std::string sha256_hex(std::string_view data) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    require(ctx && EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) == 1, "sha256 init");
    require(EVP_DigestUpdate(ctx.get(), data.data(), data.size()) == 1, "sha256 update");
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned size = 0;
    require(EVP_DigestFinal_ex(ctx.get(), digest.data(), &size) == 1 && size == 32, "sha256 final");
    constexpr std::string_view hex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned i = 0; i < size; ++i) {
        out.push_back(hex[digest[i] >> 4]);
        out.push_back(hex[digest[i] & 15]);
    }
    return out;
}

std::string header_value(std::string_view response, std::string_view name) {
    const auto sep = response.find("\r\n\r\n");
    require(sep != std::string_view::npos, "missing header separator");
    std::string_view headers = response.substr(0, sep);
    std::string needle = "\r\n" + std::string(name) + ": ";
    const auto pos = headers.find(needle);
    require(pos != std::string_view::npos, "missing header " + std::string(name));
    const auto start = pos + needle.size();
    const auto end = headers.find("\r\n", start);
    return std::string(headers.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
}

std::string raw_body(std::string_view response) {
    const auto sep = response.find("\r\n\r\n");
    require(sep != std::string_view::npos, "missing body separator");
    return std::string(response.substr(sep + 4));
}

void run_compressed_save_contract() {
    auto live = std::make_shared<Fake>();
    auto offline = std::make_shared<Fake>();
    holos::Gateway gateway("127.0.0.1", 0, key, live, offline);
    std::thread worker([&] { gateway.serve(); });
    struct Stop {
        holos::Gateway& gw;
        std::thread& t;
        ~Stop() { gw.stop(); t.join(); }
    } guard{gateway, worker};

    const auto caps_resp = Client(gateway.port(), req("/v1/capabilities")).rest();
    status(caps_resp, 200);
    const auto caps = nlohmann::json::parse(json_body(caps_resp));
    const auto& off_caps = caps.at("offline");
    const auto recipe = off_caps.at("recipe").get<std::string>();
    const auto& live_caps = caps.at("live");
    require(live_caps.contains("timing") && live_caps.at("timing").at("version") == 1 &&
            live_caps.at("timing").at("granularity") == "block" &&
            live_caps.at("timing").at("coordinateSpace") == "decoded_presentation_frames" &&
            live_caps.at("timing").at("textUnits") == "utf16_original" &&
            !live_caps.at("timing").contains("sidecar"),
            "live capabilities must advertise separate v1 timing descriptor");
    require(off_caps.contains("timing") && off_caps.at("timing").at("version") == 1 &&
            off_caps.at("timing").at("granularity") == "block" &&
            off_caps.at("timing").at("coordinateSpace") == "decoded_presentation_frames" &&
            off_caps.at("timing").at("textUnits") == "utf16_original" &&
            off_caps.at("timing").at("sidecar") == "chapter.wav.timing.v1.json",
            "offline capabilities must advertise separate v1 timing descriptor with sidecar");
#ifdef HOLOS_OGG_OPUS
    require(off_caps.contains("audioFormats") && off_caps.at("audioFormats") == nlohmann::json({"pcm_s16le", "ogg_opus"}),
            "offline capabilities must advertise pcm_s16le and ogg_opus");
    require(off_caps.contains("opusProfile") && off_caps.at("opusProfile").at("codec") == "opus" &&
            off_caps.at("opusProfile").at("container") == "ogg" &&
            off_caps.at("opusProfile").at("inputSampleRate") == 24000 &&
            off_caps.at("opusProfile").at("outputSampleRate") == 48000,
            "offline capabilities must advertise opusProfile");
#else
    require(!off_caps.contains("audioFormats") && !off_caps.contains("opusProfile"),
            "offline capabilities must omit opus when HOLOS_ENABLE_OGG_OPUS=OFF");
#endif

    auto make_body = [&](std::optional<std::string_view> fmt) {
        nlohmann::json cfg{{"recipe", recipe}, {"speed", 1.0}};
        if (fmt) cfg["audioFormat"] = *fmt;
        nlohmann::json body{
            {"config", std::move(cfg)},
            {"chapters", nlohmann::json::array({
                {{"id", 1}, {"blocks", nlohmann::json::array({
                    {{"id", 0}, {"text", "first"}},
                    {{"id", 2}, {"text", "second"}}
                })}}
            })}
        };
        return body.dump();
    };

    // Invalid audioFormat rejected with 422
    const auto bad_fmt = Client(gateway.port(), put_req("/v1/jobs/00000000000000000000000000000001", make_body("mp3"))).rest();
    status(bad_fmt, 422);
    require(nlohmann::json::parse(json_body(bad_fmt)).at("error") == "unsupported_audio_format", "invalid format error");

    // Legacy default PCM job produces chapter.wav and 404s on chapter.ogg
    const std::string pcm_id = "00000000000000000000000000000002";
    const auto pcm_submit = Client(gateway.port(), put_req("/v1/jobs/" + pcm_id, make_body(std::nullopt))).rest();
    status(pcm_submit, 202);
    require(!nlohmann::json::parse(json_body(pcm_submit)).contains("audioFormat"), "default job omits audioFormat");
    for (int i = 0; i < 200; ++i) {
        const auto poll = Client(gateway.port(), req("/v1/jobs/" + pcm_id)).rest();
        status(poll, 200);
        if (nlohmann::json::parse(json_body(poll)).at("state") == "ready") break;
        std::this_thread::sleep_for(10ms);
    }
    const auto pcm_wav = Client(gateway.port(), req("/v1/jobs/" + pcm_id + "/chapters/1/chapter.wav")).rest();
    status(pcm_wav, 200);
    require(header_value(pcm_wav, "Content-Type") == "audio/wav", "pcm wav mime");
    status(Client(gateway.port(), req("/v1/jobs/" + pcm_id + "/chapters/1/chapter.ogg")).rest(), 404);
    status(Client(gateway.port(), delete_req("/v1/jobs/" + pcm_id)).rest(), 202);

    // Opt-in ogg_opus job
    const std::string opus_id = "00000000000000000000000000000003";
    const auto opus_body = make_body("ogg_opus");
    const auto opus_submit = Client(gateway.port(), put_req("/v1/jobs/" + opus_id, opus_body)).rest();
#ifndef HOLOS_OGG_OPUS
    status(opus_submit, 422);
    require(nlohmann::json::parse(json_body(opus_submit)).at("error") == "unsupported_audio_format",
            "ogg_opus must be rejected when HOLOS_ENABLE_OGG_OPUS=OFF");
#else
    status(opus_submit, 202);
    const auto receipt = nlohmann::json::parse(json_body(opus_submit));
    require(receipt.at("audioFormat") == "ogg_opus", "submit receipt audioFormat");
    require(receipt.at("requestSha256") == sha256_hex(opus_body), "submit receipt requestSha256");

    // Idempotent retry succeeds; conflicting format on same job id returns 409
    status(Client(gateway.port(), put_req("/v1/jobs/" + opus_id, opus_body)).rest(), 202);
    status(Client(gateway.port(), put_req("/v1/jobs/" + opus_id, make_body("pcm_s16le"))).rest(), 409);

    nlohmann::json final_status;
    for (int i = 0; i < 200; ++i) {
        const auto poll = Client(gateway.port(), req("/v1/jobs/" + opus_id)).rest();
        status(poll, 200);
        final_status = nlohmann::json::parse(json_body(poll));
        if (final_status.at("state") == "ready") break;
        std::this_thread::sleep_for(10ms);
    }
    require(final_status.at("state") == "ready", "opus job ready");
    require(final_status.at("audioFormat") == "ogg_opus", "status audioFormat");
    status(Client(gateway.port(), req("/v1/jobs/" + opus_id + "/chapters/1/chapter.wav")).rest(), 404);

    auto fetch = [&](std::string_view name, std::string_view expected_mime) {
        const auto resp = Client(gateway.port(), req("/v1/jobs/" + opus_id + "/chapters/1/" + std::string(name))).rest();
        status(resp, 200);
        require(header_value(resp, "Content-Type") == expected_mime, "artifact mime");
        const auto data = raw_body(resp);
        require(std::stoull(header_value(resp, "Content-Length")) == data.size(), "artifact content-length");
        require(header_value(resp, "X-Holos-Content-SHA256") == sha256_hex(data), "artifact sha256");
        return data;
    };

    const auto ogg_data = fetch("chapter.ogg", "audio/ogg");
    const auto idx_data = fetch("chapter.wav.idx", "text/plain");
    const auto ready_data = fetch("chapter.wav.ready", "text/plain");

    // Parse ready manifest and verify per-artifact digests/lengths
    std::map<std::string, std::string> kv;
    std::size_t pos = 0;
    while (pos < ready_data.size()) {
        const auto nl = ready_data.find('\n', pos);
        const auto line = ready_data.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        const auto eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    require(kv["version"] == "2", "ready version");
    require(kv["sampleRate"] == "24000", "ready sampleRate");
    require(kv["blockCount"] == "2", "ready blockCount");
    require(kv["audioFormat"] == "ogg_opus", "ready audioFormat");
    require(kv["audioFile"] == "chapter.ogg", "ready audioFile");
    require(std::stoull(kv["audioBytes"]) == ogg_data.size(), "ready audioBytes");
    require(kv["audioSha256"] == sha256_hex(ogg_data), "ready audioSha256");
    require(std::stoull(kv["indexBytes"]) == idx_data.size(), "ready indexBytes");
    require(kv["indexSha256"] == sha256_hex(idx_data), "ready indexSha256");
    const auto data_bytes = std::stoull(kv["dataBytes"]);
    const auto expected_24k_frames = data_bytes / 2;
    // Fake emits 3 samples per block + 6240 pause samples (24000 * 260 / 1000) -> 6243 per block, 12486 total.
    require(expected_24k_frames == 12486, "canonical 24k frame count");
    require(idx_data == "0\t0\t3\n2\t6243\t3\n", "canonical idx offsets starting at frame 0");

    // Decode chapter.ogg and verify exact presentation frames after pre-skip and end-trim
    ogg_sync_state oy{};
    ogg_sync_init(&oy);
    char* buf = ogg_sync_buffer(&oy, static_cast<long>(ogg_data.size()));
    std::memcpy(buf, ogg_data.data(), ogg_data.size());
    ogg_sync_wrote(&oy, static_cast<long>(ogg_data.size()));
    ogg_page og{};
    ogg_stream_state os{};
    bool os_init = false;
    int err = OPUS_OK;
    OpusDecoder* dec = opus_decoder_create(48000, 1, &err);
    require(dec && err == OPUS_OK, "opus decoder create");
    std::uint16_t pre_skip = 0;
    std::int64_t final_granule = -1;
    std::size_t decoded_48k = 0;
    std::vector<std::int16_t> frame(5760);
    int pkt_idx = 0;
    while (ogg_sync_pageout(&oy, &og) == 1) {
        if (!os_init) { ogg_stream_init(&os, ogg_page_serialno(&og)); os_init = true; }
        ogg_stream_pagein(&os, &og);
        ogg_packet op{};
        while (ogg_stream_packetout(&os, &op) == 1) {
            if (pkt_idx == 0) {
                require(op.bytes >= 19 && std::memcmp(op.packet, "OpusHead", 8) == 0, "OpusHead");
                pre_skip = static_cast<std::uint16_t>(op.packet[10] | (op.packet[11] << 8));
            } else if (pkt_idx == 1) {
                require(op.bytes >= 8 && std::memcmp(op.packet, "OpusTags", 8) == 0, "OpusTags");
            } else {
                const int n = opus_decode(dec, op.packet, static_cast<opus_int32>(op.bytes), frame.data(), 5760, 0);
                require(n > 0, "opus decode");
                decoded_48k += static_cast<std::size_t>(n);
                if (op.e_o_s) final_granule = op.granulepos;
            }
            ++pkt_idx;
        }
    }
    opus_decoder_destroy(dec);
    if (os_init) ogg_stream_clear(&os);
    ogg_sync_clear(&oy);
    require(std::stoul(kv["preSkip48k"]) == pre_skip, "ready preSkip48k matches OpusHead");
    require(final_granule >= static_cast<std::int64_t>(pre_skip), "final granule >= pre_skip");
    require(decoded_48k >= static_cast<std::size_t>(final_granule), "no tail truncation");
    require(static_cast<std::size_t>(final_granule - pre_skip) == expected_24k_frames * 2,
            "decoded 48k presentation frames match canonical 24k dataBytes");

    status(Client(gateway.port(), delete_req("/v1/jobs/" + opus_id)).rest(), 202);
#endif
}

void run_optional_timing_publication_contract() {
    namespace fs = std::filesystem;
    constexpr auto sidecar = "chapter.wav.timing.v1.json";
    const auto stage = std::string(sidecar) + ".part";
    TestJobSpool spool("holos-s115-spool-test");
    class FaultEngine final : public holos::Engine {
        const TestJobSpool& spool_;
        const std::string& stage_;
        size_t sequence_ = 0;
    public:
        std::atomic_int at_promotion = 0, release_promotion = 0;
        FaultEngine(const TestJobSpool& spool, const std::string& stage) : spool_(spool), stage_(stage) {}
        std::string_view backend() const noexcept override { return "onnx-test"; }
        holos::EngineResult synthesize(std::string_view text, float, holos::PcmSink& sink) override {
            if (!sink.send(std::array<std::int16_t, 3>{1, -2, 3})) return holos::EngineResult::cancelled;
            const auto chapter = spool_.root() / std::to_string(++sequence_) / "7";
            if (text == "timing stage") {
                require(fs::create_directory(chapter / stage_), "block timing staging open");
            } else if (text == "timing promote") {
                require(fs::create_directory(chapter / "chapter.wav.timing.v1.json"), "block timing promotion");
                const auto current = ++at_promotion;
                const auto deadline = std::chrono::steady_clock::now() + 3s;
                while (release_promotion < current) {
                    if (sink.cancelled()) return holos::EngineResult::cancelled;
                    if (std::chrono::steady_clock::now() >= deadline) return holos::EngineResult::failed;
                    std::this_thread::sleep_for(2ms);
                }
            } else if (text == "timing digest") {
                const auto file = chapter / stage_;
                std::ofstream dest(file);
                dest.close();
                require(static_cast<bool>(dest), "create write-only timing stage");
                fs::permissions(file, fs::perms::owner_write);
                // Root can still read a write-only file; a sink instead makes the
                // digest read back zero bytes after successfully accepting the write.
                if (::access(file.c_str(), R_OK) == 0) {
                    fs::remove(file);
                    fs::create_symlink("/dev/null", file);
                }
            } else if (text == "required audio") {
                const auto name = fs::exists(chapter / "chapter.ogg.part") ? "chapter.ogg" : "chapter.wav";
                require(fs::create_directory(chapter / name), "block required audio promotion");
            } else if (text == "required index") {
                require(fs::create_directory(chapter / "chapter.wav.idx"), "block required index promotion");
            } else if (text == "required ready") {
                require(fs::create_directory(chapter / "chapter.wav.ready"), "block required ready promotion");
            }
            return holos::EngineResult::completed;
        }
    };

    auto offline = std::make_shared<FaultEngine>(spool, stage);
    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    holos::Gateway gateway("127.0.0.1", 0, key, std::make_shared<Fake>(), offline, {}, std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct Stop {
        holos::Gateway& gateway;
        std::thread& worker;
        ~Stop() { gateway.stop(); worker.join(); }
    } stop{gateway, worker};

    const auto spool_dir = spool.root();
    auto get = [&](std::string_view path) { return Client(gateway.port(), req(path)).rest(); };
    auto verify = [&](const std::string& path, std::string_view mime) {
        const auto response = get(path);
        status(response, 200);
        const auto body = raw_body(response);
        require(header_value(response, "Content-Type") == mime, "saved artifact type");
        require(std::stoull(header_value(response, "Content-Length")) == body.size(), "saved artifact length");
        require(header_value(response, "X-Holos-Content-SHA256") == sha256_hex(body), "saved artifact digest");
        return body;
    };

    auto diagnostics = [&] {
        const auto response = get("/v1/diagnostics/timings");
        status(response, 200);
        require(response.find("holos-chapters-") == std::string::npos &&
                response.find("required ready") == std::string::npos, "storage metrics must not leak paths or input");
        return nlohmann::json::parse(json_body(response));
    };
    size_t sequence = 0, failed_jobs = 0;
    int promotion_count = 0;
    auto run_cases = [&](bool opus) {
        const std::string audio = opus ? "chapter.ogg" : "chapter.wav";
        for (const std::string_view fault : {"control", "timing stage", "timing promote", "timing digest",
                                            "required audio", "required index", "required ready"}) {
            auto id = std::to_string(++sequence);
            id.insert(0, 32 - id.size(), '0');
            const auto job = "/v1/jobs/" + id;
            const auto route = job + "/chapters/7/";
            const auto chapter = spool_dir / std::to_string(sequence) / "7";
            const nlohmann::json body = {
                {"config", {{"recipe", offline->recipe()}, {"speed", 1.0},
                            {"audioFormat", opus ? "ogg_opus" : "pcm_s16le"}}},
                {"chapters", {{{"id", 7}, {"blocks", {{{"id", 2}, {"text", fault}}}}}}},
            };
            const auto submit = Client(gateway.port(), put_req(job, body.dump())).rest();
            status(submit, 202);
            const auto receipt = nlohmann::json::parse(json_body(submit));
            if (opus) require(receipt.at("audioFormat") == "ogg_opus", "negotiated Ogg Opus");
            if (fault == "timing promote") {
                counter(offline->at_promotion, ++promotion_count);
                status(get(route + sidecar), 409);
                require(diagnostics().at("spool").at("spooledBytes") == 0, "exclude in-progress files");
                status(get(route + stage), 404);
                offline->release_promotion = promotion_count;
            }

            nlohmann::json terminal;
            const auto deadline = std::chrono::steady_clock::now() + 3s;
            do {
                const auto response = get(job);
                status(response, 200);
                terminal = nlohmann::json::parse(json_body(response));
                if (terminal.at("state") == "ready" || terminal.at("state") == "failed") break;
                std::this_thread::sleep_for(2ms);
            } while (std::chrono::steady_clock::now() < deadline);
            const bool required_fault = fault.starts_with("required");
            const std::string context = audio + " / " + std::string(fault);
            require(terminal.at("completedBlocks") == 1, context + ": audio synthesized");
            require(terminal.at("chapters").at(0).at("ready") == !required_fault, context + ": chapter visibility");
            const auto diag = diagnostics();
            require(diag.at("events").size() == sequence && diag.at("counters").at("save").at("total") == sequence,
                    context + ": one event per terminal job");
            const auto& event = diag.at("events").back();
            require(event.at("synthesisStatus") == "succeeded" && event.at("pcmFrames") == 3,
                    context + ": engine completed");
            std::uint64_t retained = 0;
            if (required_fault) {
                ++failed_jobs;
                require(event.at("outcome") == "failed" && event.at("deliveryStatus") == "failed" &&
                        event.at("failureStage") == "publication", context + ": publication failed, not synthesis");
                require(terminal.at("state") == "failed" && terminal.at("failureCode") == "artifact_publish_failed",
                        context + ": required failure is terminal");
                status(get(route + audio), 409);
                status(get(route + "chapter.wav.idx"), 409);
                status(get(route + "chapter.wav.ready"), 409);
                status(get(route + sidecar), 409);
                require(!fs::exists(chapter), context + ": failed chapter scrubbed");
            } else {
                require(terminal.at("state") == "ready" && !terminal.contains("failureCode"), context + ": job ready");
                require(event.at("outcome") == "completed" && event.at("deliveryStatus") == "succeeded" &&
                        !event.contains("failureStage"), context + ": optional timing failure is not terminal");
                const auto audio_bytes = verify(route + audio, opus ? "audio/ogg" : "audio/wav");
                const auto index = verify(route + "chapter.wav.idx", "text/plain");
                const auto ready = verify(route + "chapter.wav.ready", "text/plain");
                retained = audio_bytes.size() + index.size() + ready.size();
                require(audio_bytes.starts_with(opus ? "OggS" : "RIFF"), context + ": audio format");
                require(index == "2\t0\t3\n", context + ": block index");
                require(ready.starts_with("version=2\nsampleRate=24000\ndataBytes=12486\nblockCount=1\n"),
                        context + ": ready marker");
                if (opus) {
                    require(ready.find("audioSha256=" + sha256_hex(audio_bytes) + "\n") != std::string::npos &&
                            ready.find("indexSha256=" + sha256_hex(index) + "\n") != std::string::npos,
                            context + ": Opus manifest verifies audio and index");
                }
                if (fault == "control") {
                    const auto sidecar_bytes = verify(route + sidecar, "application/json");
                    retained += sidecar_bytes.size();
                    const auto timing = holos::parse_chapter_timing_json(sidecar_bytes);
                    const auto seed = receipt.at("recipe").get<std::string>() + ":" +
                                      receipt.at("requestSha256").get<std::string>() + ":" + id;
                    require(timing && holos::validate_chapter_timing(*timing, sha256_hex(seed).substr(0, 40),
                                                                   24000, 12486, {{2, 0, 3, fault.size()}}),
                            context + ": timing bound to verified chapter");
                } else {
                    status(get(route + sidecar), 404);
                    require(!fs::exists(fs::symlink_status(chapter / sidecar)), context + ": final sidecar scrubbed");
                }
                require(!fs::exists(fs::symlink_status(chapter / stage)), context + ": timing stage scrubbed");
            }
            require(diag.at("counters").at("save").at("failed") == failed_jobs, context + ": failed counter");
            require(diag.at("spool").at("spooledBytes") == retained, context + ": exact retained bytes");
            status(get(route + stage), 404);
            status(Client(gateway.port(), delete_req(job)).rest(), 202);
            status(get(job), 404);
            require(diagnostics().at("spool").at("spooledBytes") == 0, context + ": delete releases spool");
        }
    };
    run_cases(false);
#ifdef HOLOS_OGG_OPUS
    run_cases(true);
#endif
}

void run_save_segments_contract() {
    TestJobSpool spool("holos-save-segments");
    auto offline = std::make_shared<Fake>();
    const auto base = std::chrono::steady_clock::now();
    std::atomic_int minutes = 0;
    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    addons.jobs_clock = [&] { return base + std::chrono::minutes(minutes.load()); };
    holos::Gateway gateway("127.0.0.1", 0, key, std::make_shared<Fake>(), offline, {}, std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct Stop {
        holos::Gateway& gateway;
        std::thread& worker;
        ~Stop() { gateway.stop(); worker.join(); }
    } stop{gateway, worker};
    auto get = [&](const std::string& path, int expected = 200) {
        const auto response = Client(gateway.port(), req(path)).rest();
        status(response, expected);
        return raw_body(response);
    };
    auto diagnostics = [&] { return nlohmann::json::parse(get("/v1/diagnostics/timings")); };
    auto submit = [&](const nlohmann::json& body) {
        const auto response = Client(gateway.port(), req("/v1/jobs", body.dump())).rest();
        status(response, 202);
        return "/v1/jobs/" + nlohmann::json::parse(json_body(response)).at("id").get<std::string>();
    };
    auto terminal = [&](const std::string& path) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        do {
            auto state = nlohmann::json::parse(get(path));
            if (state.at("state") != "rendering" && state.at("state") != "queued") return state;
            std::this_thread::sleep_for(2ms);
        } while (std::chrono::steady_clock::now() < deadline);
        throw std::runtime_error("Save job did not terminate");
    };
    auto release = [&](const std::string& path) {
        status(Client(gateway.port(), delete_req(path)).rest(), 202);
    };

    // Hold the worker to place a staging collision before the second job can enter the engine.
    offline->mode = Fake::after;
    const nlohmann::json single = {{"blocks", {{{"id", 1}, {"text", "private staging fixture"}}}}};
    const auto held = submit(single);
    counter(offline->entered, 1);
    const auto blocked = submit(single);
    require(std::filesystem::create_directory(spool.root() / "2" / "0"), "reserve chapter directory");
    release(held);
    require(terminal(held).at("state") == "cancelled", "interrupted render cancelled");
    const auto failed = terminal(blocked);
    require(failed.at("state") == "failed" && failed.at("failureCode") == "stage_unavailable" &&
            failed.at("completedBlocks") == 0 && offline->entered == 1, "staging failure before inference");
    get(blocked + "/chapter.wav.ready", 409);
    const auto diag = diagnostics();
    const auto& events = diag.at("events");
    require(events.size() == 2 && events[0].at("outcome") == "cancelled" &&
            events[0].at("synthesisStatus") == "cancelled" && !events[0].contains("failureStage"),
            "render cancellation is not a storage failure");
    require(events[1].at("outcome") == "failed" && events[1].at("synthesisStatus") == "not_started" &&
            events[1].at("deliveryStatus") == "failed" && events[1].at("failureStage") == "staging" &&
            events[1].at("serverFirstPcmMs").is_null() && events[1].at("pcmFrames") == 0 &&
            diag.at("counters").at("save").at("failed") == 1, "staging failure diagnostics");
    release(held);
    release(blocked);
    offline->mode = Fake::normal;

    auto run_cases = [&](bool opus) {
        const std::array<std::string, 4> names{opus ? "chapter.ogg" : "chapter.wav",
            "chapter.wav.idx", "chapter.wav.ready", "chapter.wav.timing.v1.json"};
        for (int silent = 0; silent <= 3; ++silent) {
            const bool complete = silent == 3;
            std::array<std::string, 3> segments{"first", "middle", "last"};
            if (!complete) segments[silent] = "no speech";
            const auto path = submit({
                {"config", {{"recipe", offline->recipe()}, {"speed", 1.0},
                            {"audioFormat", opus ? "ogg_opus" : "pcm_s16le"}}},
                {"chapters", nlohmann::json::array({
                    {{"id", 3}, {"blocks", {{{"id", 2}, {"segments", {"first", "last"}}}}}},
                    {{"id", 7}, {"blocks", {{{"id", 4}, {"segments", segments}}}}},
                })},
            });
            const auto state = terminal(path);
            require(state.at("state") == (complete ? "ready" : "failed") &&
                    state.at("completedBlocks") == (complete ? 2 : 1) && state.at("totalBlocks") == 2 &&
                    state.at("chapters")[0].at("ready") == true && state.at("chapters")[1].at("ready") == complete,
                    "every segment must emit PCM before the block is complete");
            if (!complete) require(state.at("failureCode") == "no_speech", "stable silent-segment reason");
            std::uint64_t retained = 0;
            for (int chapter : {3, 7}) {
                const auto route = path + "/chapters/" + std::to_string(chapter) + "/";
                if (chapter == 7 && !complete) {
                    for (const auto& name : names) get(route + name, 409);
                    continue;
                }
                const auto audio = get(route + names[0]);
                const auto index = get(route + names[1]);
                const auto marker = get(route + names[2]);
                const auto sidecar = get(route + names[3]);
                retained += audio.size() + index.size() + marker.size() + sidecar.size();
                const auto timing = holos::parse_chapter_timing_json(sidecar);
                const unsigned speech = chapter == 3 ? 6 : 9;
                const unsigned bytes = 2 * (speech + 6240);
                require(index == (chapter == 3 ? "2\t0\t6\n" : "4\t0\t9\n") &&
                        marker.find("\ndataBytes=" + std::to_string(bytes) + "\n") != std::string::npos &&
                        timing && timing->data_bytes == bytes && timing->blocks.size() == 1 &&
                        timing->blocks[0].speech_frames == speech, "one indexed span and one pause per block");
                if (opus) require(audio.starts_with("OggS"), "negotiated chapter is Ogg");
                else {
                    const std::string frame("\x01\x00\xfe\xff\x03\x00", 6);
                    const auto spoken = chapter == 3 ? frame + frame : frame + frame + frame;
                    require(audio.substr(44) == spoken + std::string(12480, '\0'), "exact joined PCM and trailing pause");
                }
            }
            const auto snapshot = diagnostics();
            require(snapshot.at("spool").at("spooledBytes") == retained, "count only retained complete chapters");
            if (complete) {
                minutes += 16;
                require(diagnostics().at("spool").at("spooledBytes") == 0, "expired chapters leave spool accounting");
                get(path, 404);
            } else {
                const auto& event = snapshot.at("events").back();
                require(event.at("synthesisStatus") == "no_speech" && event.at("deliveryStatus") == "not_started" &&
                        !event.contains("failureStage"), "silent segment is not a storage failure");
                release(path);
            }
        }
    };
    run_cases(false);
#ifdef HOLOS_OGG_OPUS
    run_cases(true);
#endif
}

void run_operator_metrics_correlation() {
    auto live = std::make_shared<Fake>();
    auto offline = std::make_shared<DelayedFake>();
    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    holos::Gateway gateway("127.0.0.1", 0, key, live, offline, {}, std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct StopGuard {
        holos::Gateway& g;
        std::thread& t;
        ~StopGuard() { g.stop(); t.join(); }
    } guard{gateway, worker};

    // 1. Anonymous /healthz must remain minimal (exact 2 keys: status, backend).
    {
        auto hz = Client(gateway.port(), req("/healthz", "", "")).rest();
        status(hz, 200);
        const auto body = nlohmann::json::parse(json_body(hz));
        require(body.size() == 2 && body.at("status") == "ready" && body.at("backend") == "onnx-test",
                "anonymous /healthz must stay minimal");
    }

    // 2. Play capacity rejection (503 synthesis_busy) while Play slot is held.
    live->mode = Fake::after;
    {
        Client active_play(gateway.port(), req("/v1/synthesize", R"({"text":"SENTINEL_PLAY_HOLD"})"));
        status(active_play.until("\r\n\r\n"), 200);
        active_play.until(std::string_view("\xFE\xFF\r\n", 4));
        counter(live->entered, 1);

        // Snapshot during active Play must show activePlay == 1.
        auto mid_diag = nlohmann::json::parse(json_body(
            Client(gateway.port(), req("/v1/diagnostics/timings")).rest()));
        require(mid_diag.at("activePlaySlots").get<int>() == 1, "activePlaySlots == 1 while busy");
        require(mid_diag.at("slots").at("activePlay").get<int>() == 1, "slots.activePlay == 1 while busy");

        // Second concurrent Play must return 503 synthesis_busy and increment play.rejected_busy.
        auto busy = Client(gateway.port(), req("/v1/synthesize", R"({"text":"SENTINEL_PLAY_REJECT"})")).rest();
        status(busy, 503);
    }
    counter(live->cancelled, 1);
    std::this_thread::sleep_for(15ms);
    live->mode = Fake::normal;

    // 3. Save queue_full (503) when 4 jobs are held, plus ring-buffer eviction check (>64 Play events).
    {
        std::lock_guard lock(offline->mu);
        offline->hold_first = true;
        offline->first_entered = false;
    }
    const std::string body_hold = R"({"blocks":[{"id":1,"text":"HOLD_FIRST_SAVE"}]})";
    const std::string body_save = R"({"blocks":[{"id":1,"text":"SENTINEL_QUEUE_SAVE"}]})";
    std::vector<std::string> job_ids;
    for (int i = 0; i < 4; ++i) {
        auto r = Client(gateway.port(), req("/v1/jobs", i == 0 ? body_hold : body_save)).rest();
        status(r, 202);
        job_ids.push_back(nlohmann::json::parse(json_body(r)).at("id").get<std::string>());
        if (i == 0) {
            std::unique_lock lock(offline->mu);
            require(offline->cv.wait_for(lock, 2s, [&] { return offline->first_entered; }), "job 0 entered worker");
        }
    }
    // 5th Save must return 503 queue_full.
    auto qfull = Client(gateway.port(), req("/v1/jobs", body_save)).rest();
    status(qfull, 503);

    {
        auto mid_diag = nlohmann::json::parse(json_body(
            Client(gateway.port(), req("/v1/diagnostics/timings")).rest()));
        require(mid_diag.at("slots").at("activeSaveJobs").get<std::size_t>() == 4, "activeSaveJobs == 4");
        require(mid_diag.at("slots").at("renderingSaveJobs").get<std::size_t>() == 1, "renderingSaveJobs == 1");
        require(mid_diag.at("slots").at("saveQueueDepth").get<std::size_t>() == 3, "saveQueueDepth == 3");
        require(mid_diag.at("counters").at("save").at("rejected_queue_full").get<std::uint64_t>() == 1,
                "save.rejected_queue_full == 1");
    }

    // Cancel the 3 queued jobs and release job 0 so it completes.
    for (size_t i = 1; i < job_ids.size(); ++i) {
        status(Client(gateway.port(), delete_req("/v1/jobs/" + job_ids[i])).rest(), 202);
    }
    {
        std::lock_guard lock(offline->mu);
        offline->hold_first = false;
    }
    offline->cv.notify_all();
    for (int i = 0; i < 200; ++i) {
        auto poll = Client(gateway.port(), req("/v1/jobs/" + job_ids[0])).rest();
        status(poll, 200);
        if (nlohmann::json::parse(json_body(poll)).at("state") == "ready") break;
        std::this_thread::sleep_for(5ms);
    }
    status(Client(gateway.port(), delete_req("/v1/jobs/" + job_ids[0])).rest(), 202);

    // 4. Exceed 64-event ring buffer with 65 Play requests and verify cumulative counters stay exact.
    for (int i = 0; i < 65; ++i) {
        auto r = Client(gateway.port(), req("/v1/synthesize", R"({"text":"SENTINEL_RING_PLAY"})")).rest();
        status(r, 200);
    }

    auto final_resp = Client(gateway.port(), req("/v1/diagnostics/timings")).rest();
    status(final_resp, 200);
    const auto final_raw = json_body(final_resp);
    require(final_raw.find("SENTINEL_") == std::string::npos, "no synthetic sentinel text in diagnostics");
    require(final_raw.find(std::string(key)) == std::string::npos, "no bearer token in diagnostics");
    require(final_raw.find("holos-uk") == std::string::npos, "no voice id in diagnostics");

    const auto diag = nlohmann::json::parse(final_raw);
    const auto& c = diag.at("counters");
    // Play: 1 cancelled + 1 rejected_busy + 65 completed = 67
    require(c.at("play").at("total").get<std::uint64_t>() == 67, "play.total == 67");
    require(c.at("play").at("completed").get<std::uint64_t>() == 65, "play.completed == 65");
    require(c.at("play").at("cancelled").get<std::uint64_t>() == 1, "play.cancelled == 1");
    require(c.at("play").at("rejected_busy").get<std::uint64_t>() == 1, "play.rejected_busy == 1");
    // Save: 1 completed + 3 cancelled + 1 rejected_queue_full = 5
    require(c.at("save").at("total").get<std::uint64_t>() == 5, "save.total == 5");
    require(c.at("save").at("completed").get<std::uint64_t>() == 1, "save.completed == 1");
    require(c.at("save").at("cancelled").get<std::uint64_t>() == 3, "save.cancelled == 3");
    require(c.at("save").at("rejected_queue_full").get<std::uint64_t>() == 1, "save.rejected_queue_full == 1");
    // Ring buffer: 72 recorded, 64 retained, 8 evicted.
    require(c.at("recordedEvents").get<std::uint64_t>() == 72, "recordedEvents == 72");
    require(c.at("retainedEvents").get<std::uint64_t>() == 64, "retainedEvents == 64");
    require(c.at("evictedEvents").get<std::uint64_t>() == 8, "evictedEvents == 8");
    require(diag.at("events").size() == 64, "events ring size == 64");
}


void run_timing_sidecar_emission_contract() {
    // Deterministic sentence-span engine mimicking HolosTTS SpeechModel span boundaries
    // (100 ms inter-sentence silence, speed-scaled deterministic frame lengths, 24 kHz & 48 kHz).
    class SentenceSpanFake final : public holos::Engine {
        std::string voice_id_;
        std::string recipe_id_;
        int sample_rate_;
    public:
        SentenceSpanFake(std::string voice, std::string recipe, int rate)
            : voice_id_(std::move(voice)), recipe_id_(std::move(recipe)), sample_rate_(rate) {}
        std::string_view voice() const noexcept override { return voice_id_; }
        std::string_view recipe() const noexcept override { return recipe_id_; }
        std::string_view model_id() const noexcept override { return "holos-tts"; }
        int rate() const noexcept override { return sample_rate_; }
        std::string_view backend() const noexcept override { return "fake-holos-span"; }
        std::string_view offline_timing_granularity() const noexcept override { return "sentence"; }
        bool supports_prepared_text() const noexcept override { return true; }
        bool valid_prepared_text(std::string_view text) const override {
            return !holos::frontend::has_literal_digits(text);
        }
        holos::EngineResult synthesize(std::string_view text, float speed, holos::PcmSink& sink) override {
            return render_spans(text, speed, sink, false);
        }
        holos::EngineResult synthesize_prepared(std::string_view text, float speed, holos::PcmSink& sink) override {
            return render_spans(text, speed, sink, true);
        }
    private:
        holos::EngineResult render_spans(std::string_view text, float speed, holos::PcmSink& sink, bool prepared) {
            const auto spans = holos::frontend::plan_speech_spans(text, 180, prepared);
            std::uint64_t emitted = 0;
            bool any = false;
            const std::size_t sentence_pause = static_cast<std::size_t>(sample_rate_ / 10); // 100 ms
            const std::size_t clause_pause = static_cast<std::size_t>((sample_rate_ * 35) / 1000); // 35 ms
            for (const auto& sp : spans) {
                if (sink.cancelled()) return holos::EngineResult::cancelled;
                if (any && sp.break_before == holos::frontend::SpanBreak::Sentence) {
                    std::vector<std::int16_t> sil(sentence_pause, 0);
                    if (!sink.send(sil)) return holos::EngineResult::cancelled;
                    emitted += sentence_pause;
                } else if (any && sp.break_before == holos::frontend::SpanBreak::Clause) {
                    std::vector<std::int16_t> sil(clause_pause, 0);
                    if (!sink.send(sil)) return holos::EngineResult::cancelled;
                    emitted += clause_pause;
                }
                const std::uint64_t start_f = emitted;
                // Deterministic speech duration proportional to UTF-16 length and inverse speed
                const std::size_t base_frames = std::max<std::size_t>(
                    static_cast<std::size_t>(sample_rate_ / 20),
                    static_cast<std::size_t>((sp.utf16_end - sp.utf16_start) * (sample_rate_ / 100) / speed));
                // Emit exact span timing BEFORE the first chunk (matching SpeechModel multi-window order, #136).
                sink.emit_span(holos::TimingSpan{sp.utf16_start, sp.utf16_end, start_f, start_f + base_frames});
                const std::size_t chunk_frames = std::max<std::size_t>(1, base_frames / 3);
                std::size_t remaining = base_frames;
                while (remaining > 0) {
                    const std::size_t n = std::min(remaining, chunk_frames);
                    std::vector<std::int16_t> pcm(n, 700);
                    if (!sink.send(pcm)) return holos::EngineResult::cancelled;
                    emitted += n;
                    remaining -= n;
                }
                any = true;
            }
            return any ? holos::EngineResult::completed : holos::EngineResult::failed;
        }
    };

    auto live24 = std::make_shared<SentenceSpanFake>("holos-uk", "holos-fp32-speaker84-r4", 24000);
    auto off24 = std::make_shared<SentenceSpanFake>("holos-uk", "holos-fp32-speaker84-r4", 24000);
    auto alt24 = std::make_shared<SentenceSpanFake>("holos-uk-speaker43", "holos-fp32-speaker43-r4", 24000);
    auto flash48 = std::make_shared<SentenceSpanFake>("holos-uk", "holos-fp32-speaker84-flashsr-pcm16-r3", 48000);
    auto alt48 = std::make_shared<SentenceSpanFake>("holos-uk-speaker43", "holos-fp32-speaker43-flashsr-pcm16-r3", 48000);

    holos::AdaptiveEngines adaptive;
    adaptive.live = {alt24};
    adaptive.offline = {alt24};
    holos::AudioAddonEngines addons;
    addons.flash_live = flash48;
    addons.flash_offline = flash48;
    addons.flash_adaptive.live = {alt48};
    addons.flash_adaptive.offline = {alt48};

    holos::Gateway gateway("127.0.0.1", 0, key, live24, off24, std::move(adaptive), std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct StopGuard {
        holos::Gateway& g;
        std::thread& t;
        ~StopGuard() { g.stop(); t.join(); }
    } stop{gateway, worker};

    // 1. Capabilities truthfully advertise live=sentence (with wireFormat, no sidecar) and offline=sentence (with sidecar)
    auto caps_resp = Client(gateway.port(), req("/v1/capabilities")).rest();
    status(caps_resp, 200);
    const auto caps = nlohmann::json::parse(json_body(caps_resp));
    require(caps.at("live").at("timing").at("granularity") == "sentence" &&
            caps.at("live").at("timing").at("wireFormat") == "framed-v1" &&
            !caps.at("live").at("timing").contains("sidecar"), "live HolosTTS advertises sentence + framed-v1");
    require(caps.at("offline").at("timing").at("granularity") == "sentence" &&
            caps.at("offline").at("timing").at("sidecar") == "chapter.wav.timing.v1.json",
            "offline HolosTTS advertises sentence granularity + sidecar");

    auto run_and_verify_sidecar = [&](const std::string& job_key, const std::string& payload,
                                      int expected_rate, int expected_blocks, int expected_spans_block0,
                                      std::initializer_list<std::pair<unsigned, unsigned>> ranges = {}) {
        const std::string put_req =
            "PUT /v1/jobs/" + job_key + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " +
            std::string(key) + "\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload;
        auto sub = Client(gateway.port(), put_req).rest();
        status(sub, 202);
        const auto sub_json = nlohmann::json::parse(json_body(sub));
        const auto recipe = sub_json.at("recipe").get<std::string>();
        const auto req_sha = sub_json.at("requestSha256").get<std::string>();

        for (int i = 0; i < 200; ++i) {
            auto st = Client(gateway.port(), req("/v1/jobs/" + job_key)).rest();
            status(st, 200);
            auto sj = nlohmann::json::parse(json_body(st));
            if (sj.at("state") == "ready") break;
            require(sj.at("state") != "failed", "sidecar job must not fail");
            std::this_thread::sleep_for(10ms);
        }

        // Download chapter.wav.ready, chapter.wav.idx, and chapter.wav.timing.v1.json
        auto ready_resp = Client(gateway.port(), req("/v1/jobs/" + job_key + "/chapters/7/chapter.wav.ready")).rest();
        status(ready_resp, 200);
        auto idx_resp = Client(gateway.port(), req("/v1/jobs/" + job_key + "/chapters/7/chapter.wav.idx")).rest();
        status(idx_resp, 200);
        auto sidecar_resp = Client(gateway.port(), req("/v1/jobs/" + job_key + "/chapters/7/chapter.wav.timing.v1.json")).rest();
        status(sidecar_resp, 200);
        require(sidecar_resp.find("Content-Type: application/json") != std::string::npos, "sidecar content-type");
        require(sidecar_resp.find("X-Holos-Content-SHA256: ") != std::string::npos, "sidecar sha256 header");

        const auto sidecar_body = json_body(sidecar_resp);
        const auto parsed = holos::parse_chapter_timing_json(sidecar_body);
        require(parsed.has_value(), "sidecar parses cleanly");
        require(parsed->version == 1, "sidecar version");
        require(parsed->sample_rate == static_cast<unsigned>(expected_rate), "sidecar sampleRate");
        const bool prepared = nlohmann::json::parse(payload).at("config").contains("textMode");
        require(parsed->text_units == (prepared ? "utf16_prepared" : "utf16_original"), "sidecar textUnits");
        require(parsed->blocks.size() == static_cast<std::size_t>(expected_blocks), "sidecar block count");
        require(parsed->generation.size() == 40, "sidecar generation 40 hex");

        // Parse ready dataBytes and idx entries to verify 0-frame mismatch
        std::uint64_t ready_data_bytes = 0;
        {
            std::istringstream iss(json_body(ready_resp));
            std::string line;
            while (std::getline(iss, line)) {
                if (line.rfind("dataBytes=", 0) == 0) ready_data_bytes = std::stoull(line.substr(10));
            }
        }
        require(parsed->data_bytes == ready_data_bytes, "sidecar dataBytes matches ready");

        std::vector<holos::ExpectedBlockTiming> expected_timings;
        {
            std::istringstream iss(json_body(idx_resp));
            int bid = 0;
            std::uint64_t sframe = 0, sspeech = 0;
            while (iss >> bid >> sframe >> sspeech) {
                expected_timings.push_back({bid, sframe, sspeech, 4096});
            }
        }
        const auto validated = holos::validate_chapter_timing(
            *parsed, parsed->generation, static_cast<unsigned>(expected_rate), ready_data_bytes, expected_timings);
        require(validated.has_value(), "sidecar validates against idx+ready");
        require(validated->blocks[0].granularity == holos::TimingGranularity::sentence, "block 0 sentence granularity");
        require(validated->blocks[0].spans.size() == static_cast<std::size_t>(expected_spans_block0), "block 0 span count");
        std::size_t range_index = 0;
        for (const auto& [start, end] : ranges) {
            const auto& span = validated->blocks[0].spans.at(range_index++);
            require(span.utf16_start == start && span.utf16_end == end, "sidecar preserves submitted UTF-16 coordinates");
        }

        // Verify exact 260 ms trailing block pause between block 0 and block 1
        if (expected_blocks >= 2) {
            const std::uint64_t expected_pause = static_cast<std::uint64_t>(expected_rate) * 260 / 1000;
            const std::uint64_t actual_pause = validated->blocks[1].start_frame -
                (validated->blocks[0].start_frame + validated->blocks[0].speech_frames);
            require(actual_pause == expected_pause, "exact 260ms trailing pause between blocks");
        }
        // Verify exact inter-span gap (100 ms within a segment or 0 between adjacent mixed-voice segments)
        if (validated->blocks[0].spans.size() >= 2) {
            const std::uint64_t gap = validated->blocks[0].spans[1].start_frame - validated->blocks[0].spans[0].end_frame;
            require(gap == static_cast<std::uint64_t>(expected_rate / 10) || gap == static_cast<std::uint64_t>(expected_rate) * 135 / 1000 || gap == 0, "exact inter-span gap");
        }
        // Verify final span ends cleanly at speechFrames (0 frame drift)
        require(validated->blocks[0].spans.back().end_frame == validated->blocks[0].speech_frames,
                "zero-frame end drift");

        status(Client(gateway.port(), delete_req("/v1/jobs/" + job_key)).rest(), 202);
        return validated->blocks[0].speech_frames;
    };

    run_and_verify_sidecar("89999999999999999999999999999999",
        R"({"config":{"recipe":"holos-fp32-speaker84-r4","speed":1.0,"textMode":"reader-prepared-v1"},)"
        R"("chapters":[{"id":7,"blocks":[{"id":2,"segments":["  Привіт!  ","Далі."]}]}]})",
        24000, 1, 2, {{2, 9}, {12, 17}});
    run_and_verify_sidecar("89999999999999999999999999999998",
        R"({"config":{"recipe":"holos-fp32-speaker84-r4","speed":1.0},)"
        R"("chapters":[{"id":7,"blocks":[{"id":2,"segments":["\r\n\u00a0Сло́во𐐀!\t","\u00a0Далі."]}]}]})",
        24000, 1, 2, {{3, 12}, {15, 20}});

    // Anchored fixture: repeated words + expanded date/time + combining accents across 2 blocks
    const std::string pcm24_payload =
        R"({"config":{"recipe":"holos-fp32-speaker84-r4","speed":1.0,"textMode":"reader-prepared-v1"},)"
        R"("chapters":[{"id":7,"blocks":[)"
        R"({"id":2,"text":"Крок за кроком, крок у темряву. Зустріч двадцять другого серпня!"},)"
        R"({"id":5,"text":"Му́дрого ве́чора! Повто́римо сло́во і зно́ву сло́во."}]}]})";
    const auto frames_1x = run_and_verify_sidecar("11111111111111111111111111111111", pcm24_payload, 24000, 2, 2);

    // Rate change (speed 1.35x) produces shorter speech frames with 0-frame alignment error
    const std::string fast24_payload =
        R"({"config":{"recipe":"holos-fp32-speaker84-r4","speed":1.35,"textMode":"reader-prepared-v1"},)"
        R"("chapters":[{"id":7,"blocks":[)"
        R"({"id":2,"text":"Крок за кроком, крок у темряву. Зустріч двадцять другого серпня!"},)"
        R"({"id":5,"text":"Му́дрого ве́чора! Повто́римо сло́во і зно́ву сло́во."}]}]})";
    const auto frames_fast = run_and_verify_sidecar("22222222222222222222222222222222", fast24_payload, 24000, 2, 2);
    require(frames_fast < frames_1x, "1.35x speed produces shorter presentation timeline");

    // 48 kHz FlashSR PCM
    const std::string flash48_payload =
        R"({"config":{"recipe":"holos-fp32-speaker84-flashsr-pcm16-r3","speed":1.0,"textMode":"reader-prepared-v1","audioAddonVersion":1,"audioAddons":["flashsr"]},)"
        R"("chapters":[{"id":7,"blocks":[)"
        R"({"id":2,"text":"Крок за кроком, крок у темряву. Зустріч двадцять другого серпня!"},)"
        R"({"id":5,"text":"Му́дрого ве́чора! Повто́римо сло́во і зно́ву сло́во."}]}]})";
    const auto frames_48k = run_and_verify_sidecar("33333333333333333333333333333333", flash48_payload, 48000, 2, 2);
    require(frames_48k == frames_1x * 2, "48 kHz FlashSR timeline matches exact 2x 24 kHz frames");

#ifdef HOLOS_OGG_OPUS
    // 24 kHz trimmed Ogg Opus
    const std::string opus24_payload =
        R"({"config":{"recipe":"holos-fp32-speaker84-r4","speed":1.0,"textMode":"reader-prepared-v1","audioFormat":"ogg_opus"},)"
        R"("chapters":[{"id":7,"blocks":[)"
        R"({"id":2,"text":"Крок за кроком, крок у темряву. Зустріч двадцять другого серпня!"},)"
        R"({"id":5,"text":"Му́дрого ве́чора! Повто́римо сло́во і зно́ву сло́во."}]}]})";
    const auto frames_opus24 = run_and_verify_sidecar("44444444444444444444444444444444", opus24_payload, 24000, 2, 2);
    require(frames_opus24 == frames_1x, "24 kHz Opus sidecar matches 24 kHz PCM timeline");

    // 48 kHz FlashSR trimmed Ogg Opus
    const std::string opus48_payload =
        R"({"config":{"recipe":"holos-fp32-speaker84-flashsr-pcm16-r3","speed":1.0,"textMode":"reader-prepared-v1","audioAddonVersion":1,"audioAddons":["flashsr"],"audioFormat":"ogg_opus"},)"
        R"("chapters":[{"id":7,"blocks":[)"
        R"({"id":2,"text":"Крок за кроком, крок у темряву. Зустріч двадцять другого серпня!"},)"
        R"({"id":5,"text":"Му́дрого ве́чора! Повто́римо сло́во і зно́ву сло́во."}]}]})";
    const auto frames_opus48 = run_and_verify_sidecar("55555555555555555555555555555555", opus48_payload, 48000, 2, 2);
    require(frames_opus48 == frames_48k, "48 kHz Opus sidecar matches 48 kHz PCM timeline");
#endif

    // Mixed adaptive voices (2 segments in block 2 with different voices)
    const std::string mixed_recipe = caps.at("adaptiveVoices").at("offlineRecipe").get<std::string>();
    std::string off_84_recipe, off_43_recipe;
    for (const auto& entry : caps.at("adaptiveVoices").at("offline")) {
        if (entry.at("voice") == "holos-uk") off_84_recipe = entry.at("recipe").get<std::string>();
        if (entry.at("voice") == "holos-uk-speaker43") off_43_recipe = entry.at("recipe").get<std::string>();
    }
    require(off_84_recipe == "holos-fp32-speaker84-r4-vt135", "adaptive offline primary recipe includes transition policy");
    require(off_43_recipe == "holos-fp32-speaker43-r4-vt135", "adaptive offline alternate recipe includes transition policy");
    const std::string mixed_payload =
        R"({"config":{"recipe":")" + mixed_recipe + R"(","speed":1.0,"textMode":"reader-prepared-v1","adaptiveVoiceVersion":1},)"
        R"("chapters":[{"id":7,"blocks":[)"
        R"({"id":2,"segments":[)"
        R"({"text":"Він сказав:","voice":"holos-uk","recipe":")" + off_84_recipe + R"("},)"
        R"({"text":"Привіт, друже!","voice":"holos-uk-speaker43","recipe":")" + off_43_recipe + R"("}]},)"
        R"({"id":5,"segments":[)"
        R"({"text":"Другий абзац.","voice":"holos-uk","recipe":")" + off_84_recipe + R"("}]}]}]})";
    run_and_verify_sidecar("66666666666666666666666666666666", mixed_payload, 24000, 2, 2);

    // 7. Opt-in Live metadata timing (liveTimingVersion: 1) across PCM 24/48 kHz, Opus 24/48 kHz,
    //    explicit breakMs pause, legacy unframed fallback, and invalid version rejection.
    auto decode_chunked_body = [](const std::string& resp) -> std::string {
        const auto pos = resp.find("\r\n\r\n");
        require(pos != std::string::npos, "missing header terminator");
        std::string_view rem(resp.data() + pos + 4, resp.size() - (pos + 4));
        std::string out;
        while (!rem.empty()) {
            const auto crlf = rem.find("\r\n");
            require(crlf != std::string_view::npos, "chunk size crlf");
            const std::size_t sz = std::stoull(std::string(rem.substr(0, crlf)), nullptr, 16);
            rem.remove_prefix(crlf + 2);
            if (sz == 0) break;
            require(rem.size() >= sz + 2, "chunk payload size");
            out.append(rem.data(), sz);
            rem.remove_prefix(sz + 2);
        }
        return out;
    };

    struct ParsedLiveFrames {
        std::string audio_bytes;
        std::vector<nlohmann::json> spans;
        std::vector<std::size_t> span_audio_byte_offsets;
        std::optional<nlohmann::json> end;
    };
    auto parse_live_frames = [](const std::string& body) -> ParsedLiveFrames {
        ParsedLiveFrames res;
        std::size_t off = 0;
        while (off < body.size()) {
            require(off + 5 <= body.size(), "truncated live frame header");
            const auto ftype = static_cast<std::uint8_t>(body[off]);
            const std::uint32_t flen =
                (static_cast<std::uint32_t>(static_cast<unsigned char>(body[off + 1])) << 24) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(body[off + 2])) << 16) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(body[off + 3])) << 8) |
                static_cast<std::uint32_t>(static_cast<unsigned char>(body[off + 4]));
            off += 5;
            require(off + flen <= body.size(), "truncated live frame payload");
            const std::string_view pl(body.data() + off, flen);
            off += flen;
            if (ftype == holos::kLiveFrameAudio) {
                res.audio_bytes.append(pl.data(), pl.size());
            } else if (ftype == holos::kLiveFrameTimingSpan) {
                res.span_audio_byte_offsets.push_back(res.audio_bytes.size());
                res.spans.push_back(nlohmann::json::parse(pl));
            } else if (ftype == holos::kLiveFrameTimingEnd) {
                require(!res.end.has_value(), "duplicate TIMING_END frame");
                res.end = nlohmann::json::parse(pl);
            } else {
                require(false, "unexpected live frame type");
            }
        }
        return res;
    };

    const std::string live_text = "Крок за кроком, крок у темряву. Зустріч двадцять другого серпня!";
    for (const bool prepared : {false, true}) {
        auto live = [&](const std::string& text) {
            nlohmann::json body{{"text", text}, {"liveTimingVersion", 1}};
            if (prepared) body["textMode"] = "reader-prepared-v1";
            return Client(gateway.port(), req("/v1/synthesize", body.dump())).rest();
        };
        const auto padded = parse_live_frames(decode_chunked_body(live("  Привіт!  ")));
        const auto plain = parse_live_frames(decode_chunked_body(live("Привіт!")));
        require(padded.spans.size() == 1 && padded.spans[0].at("utf16Start") == 2 &&
                padded.spans[0].at("utf16End") == 9, "live padding shifts only text coordinates");
        require(plain.spans.size() == 1 && plain.spans[0].at("utf16Start") == 0 &&
                plain.spans[0].at("utf16End") == 7 && !plain.audio_bytes.empty() &&
                plain.audio_bytes == padded.audio_bytes, "trim keeps live PCM identical");
        status(live("\r\n\u00a0 "), 400);
    }

    // 7a. The two wide integers would both narrow to 1 in 32 bits.
    for (const auto& version : nlohmann::json::array({2, 4294967297LL, -4294967295LL, 1.0, true})) {
        const nlohmann::json bad_body{{"text", live_text}, {"textMode", "reader-prepared-v1"},
                                      {"liveTimingVersion", version}};
        auto bad_resp = Client(gateway.port(), req("/v1/synthesize", bad_body.dump())).rest();
        status(bad_resp, 400);
        require(bad_resp.find("unsupported_live_timing_version") != std::string::npos, "invalid liveTimingVersion error");
    }

    // 7b. Legacy unframed PCM 24 kHz (no liveTimingVersion) remains raw audio/pcm
    std::uint64_t legacy_pcm24_frames = 0;
    {
        const std::string body = R"({"text":")" + live_text + R"(","textMode":"reader-prepared-v1"})";
        auto resp = Client(gateway.port(), req("/v1/synthesize", body)).rest();
        status(resp, 200);
        require(resp.find("Content-Type: audio/pcm") != std::string::npos, "legacy raw pcm content-type");
        require(resp.find("X-Holos-Timing-Version:") == std::string::npos, "legacy omits timing headers");
        const auto pcm = decode_chunked_body(resp);
        require(!pcm.empty() && pcm.size() % 2 == 0, "legacy pcm valid");
        legacy_pcm24_frames = pcm.size() / 2;
    }

    // 7c. Framed live PCM 24 kHz + explicit breakMs pause (300 ms = 7200 frames)
    {
        const std::string body =
            R"({"text":")" + live_text + R"(","textMode":"reader-prepared-v1","liveTimingVersion":1,)"
            R"("narrationControlsVersion":1,"narrationControl":{"breakMs":300}})";
        auto resp = Client(gateway.port(), req("/v1/synthesize", body)).rest();
        status(resp, 200);
        require(resp.find("Content-Type: application/vnd.holos.timed-audio.v1") != std::string::npos, "timed media type");
        require(resp.find("X-Holos-Audio-Format: pcm_s16le") != std::string::npos, "timed pcm format");
        require(resp.find("X-Holos-Timing-Version: 1") != std::string::npos, "timing version header");
        require(resp.find("X-Holos-Timing-Granularity: sentence") != std::string::npos, "timing granularity header");
        const auto frames = parse_live_frames(decode_chunked_body(resp));
        require(frames.spans.size() == 2, "live pcm24 emits 2 sentence spans");
        require(frames.end.has_value(), "live pcm24 emits TIMING_END");
        require(frames.end->at("speechFrames").get<std::uint64_t>() == legacy_pcm24_frames, "speechFrames matches legacy pcm");
        require(frames.end->at("breakFrames").get<std::uint64_t>() == 7200, "explicit 300ms breakFrames == 7200");
        require(frames.end->at("totalFrames").get<std::uint64_t>() == legacy_pcm24_frames + 7200, "totalFrames == speech + break");
        require(frames.audio_bytes.size() == (legacy_pcm24_frames + 7200) * 2, "audio payload byte count exact");
        require(frames.spans.front().at("startFrame").get<std::uint64_t>() == 0, "frame 0 is first playable frame");
        require(frames.spans.back().at("endFrame").get<std::uint64_t>() == legacy_pcm24_frames, "last span ends at speechFrames");
        for (std::size_t si = 0; si < frames.spans.size(); ++si) {
            require(frames.span_audio_byte_offsets[si] <= frames.spans[si].at("startFrame").get<std::uint64_t>() * 2,
                    "s136 live pcm24 TIMING_SPAN emitted before corresponding audio");
        }
    }

    // 7d. Framed live PCM 48 kHz FlashSR (exact 2x frame scaling)
    {
        const std::string body =
            R"({"text":")" + live_text + R"(","voice":"holos-uk","recipe":"holos-fp32-speaker84-flashsr-pcm16-r3",)"
            R"("textMode":"reader-prepared-v1","audioAddonVersion":1,"audioAddons":["flashsr"],"liveTimingVersion":1})";
        auto resp = Client(gateway.port(), req("/v1/synthesize", body)).rest();
        status(resp, 200);
        require(resp.find("X-Holos-Sample-Rate: 48000") != std::string::npos, "live flashsr 48k rate");
        const auto frames = parse_live_frames(decode_chunked_body(resp));
        require(frames.spans.size() == 2 && frames.end.has_value(), "live flashsr 48k spans + end");
        require(frames.end->at("speechFrames").get<std::uint64_t>() == legacy_pcm24_frames * 2, "live 48k exact 2x frames");
        require(frames.spans.back().at("endFrame").get<std::uint64_t>() == legacy_pcm24_frames * 2, "live 48k zero drift");
        for (std::size_t si = 0; si < frames.spans.size(); ++si) {
            require(frames.span_audio_byte_offsets[si] <= frames.spans[si].at("startFrame").get<std::uint64_t>() * 2,
                    "s136 live flashsr 48k TIMING_SPAN emitted before corresponding audio");
        }
    }

#ifdef HOLOS_OGG_OPUS
    // 7e. Framed live Ogg Opus 24 kHz & 48 kHz (includes preSkip48k and exact presentation frames)
    {
        const std::string body24 =
            R"({"text":")" + live_text + R"(","textMode":"reader-prepared-v1","audioFormat":"ogg_opus","liveTimingVersion":1})";
        auto resp24 = Client(gateway.port(), req("/v1/synthesize", body24)).rest();
        status(resp24, 200);
        require(resp24.find("Content-Type: application/vnd.holos.timed-audio.v1") != std::string::npos, "timed opus media type");
        require(resp24.find("X-Holos-Audio-Format: ogg_opus") != std::string::npos, "timed opus format");
        const auto f24 = parse_live_frames(decode_chunked_body(resp24));
        require(f24.spans.size() == 2 && f24.end.has_value(), "live opus24 spans + end");
        require(f24.span_audio_byte_offsets[0] == 0, "s136 live opus24 span 0 precedes first audio frame");
        require(f24.audio_bytes.size() > 32 && f24.audio_bytes.substr(0, 4) == "OggS", "live opus24 valid OggS stream");
        require(f24.end->at("speechFrames").get<std::uint64_t>() == legacy_pcm24_frames, "live opus24 speechFrames matches pcm24");
        require(f24.end->at("preSkip48k").get<int>() > 0, "live opus24 reports positive preSkip48k");
        require(f24.end->at("opusOutputSampleRate").get<int>() == 48000, "live opus24 reports 48k output rate");

        const std::string body48 =
            R"({"text":")" + live_text + R"(","voice":"holos-uk","recipe":"holos-fp32-speaker84-flashsr-pcm16-r3",)"
            R"("textMode":"reader-prepared-v1","audioAddonVersion":1,"audioAddons":["flashsr"],"audioFormat":"ogg_opus","liveTimingVersion":1})";
        auto resp48 = Client(gateway.port(), req("/v1/synthesize", body48)).rest();
        status(resp48, 200);
        const auto f48 = parse_live_frames(decode_chunked_body(resp48));
        require(f48.spans.size() == 2 && f48.end.has_value(), "live opus48 spans + end");
        require(f48.span_audio_byte_offsets[0] == 0, "s136 live opus48 span 0 precedes first audio frame");
        require(f48.audio_bytes.substr(0, 4) == "OggS", "live opus48 valid OggS stream");
        require(f48.end->at("speechFrames").get<std::uint64_t>() == legacy_pcm24_frames * 2, "live opus48 speechFrames matches 48k");
        require(f48.end->at("preSkip48k").get<int>() > 0, "live opus48 reports positive preSkip48k");
    }
#endif
}

void run_bounded_timing_sidecar_contract() {
    struct DenseSentenceFake final : holos::Engine {
        std::string_view voice() const noexcept override { return "holos-uk"; }
        std::string_view recipe() const noexcept override { return "holos-fp32-speaker84-r4"; }
        std::string_view model_id() const noexcept override { return "holos-tts"; }
        std::string_view backend() const noexcept override { return "ort-cpu"; }
        std::string_view offline_timing_granularity() const noexcept override { return "sentence"; }
        bool supports_prepared_text() const noexcept override { return true; }
        bool valid_prepared_text(std::string_view) const override { return true; }
        holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
            std::array<std::int16_t, 12> pcm{100, -100, 80, -80, 60, -60, 40, -40, 20, -20, 10, -10};
            return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
        }
        holos::EngineResult synthesize_prepared(std::string_view text, float, holos::PcmSink& sink) override {
            const auto spans = holos::frontend::plan_speech_spans(text, 180, true);
            if (spans.empty()) return holos::EngineResult::failed;
            std::uint64_t emitted = 0;
            for (const auto& sp : spans) {
                std::array<std::int16_t, 4> pcm{120, -120, 80, -80};
                if (!sink.send(pcm)) return holos::EngineResult::cancelled;
                sink.emit_span(holos::TimingSpan{sp.utf16_start, sp.utf16_end, emitted, emitted + 4});
                emitted += 4;
            }
            return holos::EngineResult::completed;
        }
    };

    auto engine = std::make_shared<DenseSentenceFake>();
    holos::Gateway gateway("127.0.0.1", 0, key, engine, engine);
    std::thread worker([&] { gateway.serve(); });
    struct StopGuard {
        holos::Gateway& g;
        std::thread& t;
        ~StopGuard() { g.stop(); t.join(); }
    } stop{gateway, worker};

    auto caps_resp = Client(gateway.port(), req("/v1/capabilities")).rest();
    status(caps_resp, 200);
    const auto caps = nlohmann::json::parse(json_body(caps_resp));
    require(caps.at("offline").at("timing").at("maxSidecarBytes") == holos::kOfflineTimingMaxSidecarBytes,
            "s124 capabilities advertise 2 MiB sidecar byte limit");
    require(caps.at("offline").at("timing").at("maxSidecarJsonValues") == holos::kOfflineTimingMaxJsonValues,
            "s124 capabilities advertise bounded sidecar JSON value limit");

    auto run_dense_case = [&](const std::string& job_key, int block_count, const std::string& text) {
        nlohmann::json blocks = nlohmann::json::array();
        for (int i = 1; i <= block_count; ++i) {
            blocks.push_back({{"id", i}, {"text", text}});
        }
        const std::string payload = nlohmann::json{
            {"config", {{"recipe", "holos-fp32-speaker84-r4"}, {"speed", 1.0}, {"textMode", "reader-prepared-v1"}}},
            {"chapters", nlohmann::json::array({{{"id", 1}, {"blocks", std::move(blocks)}}})},
        }.dump();
        const std::string put_req =
            "PUT /v1/jobs/" + job_key + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " +
            std::string(key) + "\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload;
        auto sub = Client(gateway.port(), put_req).rest();
        status(sub, 202);
        const auto sub_json = nlohmann::json::parse(json_body(sub));

        nlohmann::json st_json;
        const auto deadline = std::chrono::steady_clock::now() + 15s;
        do {
            auto st = Client(gateway.port(), req("/v1/jobs/" + job_key)).rest();
            status(st, 200);
            st_json = nlohmann::json::parse(json_body(st));
            if (st_json.at("state") == "ready" || st_json.at("state") == "failed") break;
            std::this_thread::sleep_for(5ms);
        } while (std::chrono::steady_clock::now() < deadline);
        require(st_json.at("state") == "ready", "s124 dense job reached ready");

        auto ready_resp = Client(gateway.port(), req("/v1/jobs/" + job_key + "/chapters/1/chapter.wav.ready")).rest();
        status(ready_resp, 200);
        auto idx_resp = Client(gateway.port(), req("/v1/jobs/" + job_key + "/chapters/1/chapter.wav.idx")).rest();
        status(idx_resp, 200);
        auto sidecar_resp = Client(gateway.port(), req("/v1/jobs/" + job_key + "/chapters/1/chapter.wav.timing.v1.json")).rest();
        status(sidecar_resp, 200);

        const auto body = json_body(sidecar_resp);
        require(body.size() <= holos::kOfflineTimingMaxSidecarBytes, "s124 sidecar strictly <= 2 MiB");
        require(sidecar_resp.find("Content-Length: " + std::to_string(body.size()) + "\r\n") != std::string::npos,
                "s124 sidecar Content-Length matches body");

        const auto parsed = holos::parse_chapter_timing_json(body);
        require(parsed.has_value(), "s124 sidecar parses");
        require(holos::count_chapter_timing_json_values(*parsed) <= holos::kOfflineTimingMaxJsonValues,
                "s124 sidecar JSON values within Reader budget");
        const auto seed = sub_json.at("recipe").get<std::string>() + ":" +
                          sub_json.at("requestSha256").get<std::string>() + ":" + job_key;
        const auto expected_gen = sha256_hex(seed).substr(0, 40);

        std::uint64_t ready_bytes = 0;
        std::istringstream riss(json_body(ready_resp));
        std::string line;
        while (std::getline(riss, line)) {
            if (line.rfind("dataBytes=", 0) == 0) ready_bytes = std::stoull(line.substr(10));
        }
        std::vector<holos::ExpectedBlockTiming> exp;
        std::istringstream iiss(json_body(idx_resp));
        int bid = 0;
        std::uint64_t sf = 0, sp = 0;
        while (iiss >> bid >> sf >> sp) exp.push_back({bid, sf, sp, text.size()});

        const auto validated = holos::validate_chapter_timing(*parsed, expected_gen, 24000, ready_bytes, exp);
        require(validated.has_value(), "s124 sidecar passes generation, dataBytes, and index validation");
        status(Client(gateway.port(), delete_req("/v1/jobs/" + job_key)).rest(), 202);
        return *validated;
    };

    // Control: below-limit chapter keeps all sentence spans intact.
    std::string four_sentences = "Перше. Друге. Третє. Четверте.";
    const auto ctrl = run_dense_case("12412412412412412412412412412401", 4, four_sentences);
    require(ctrl.blocks.size() == 4, "s124 control 4 blocks");
    for (const auto& blk : ctrl.blocks) {
        require(blk.granularity == holos::TimingGranularity::sentence && blk.spans.size() == 4,
                "s124 control preserves all sentence spans");
    }

    // Overflow: 1,024 blocks x 36 short sentences (> 2 MiB uncompacted!) stays <= 2 MiB with leading
    // sentence spans preserved and trailing blocks explicitly downgraded to granularity="block".
    std::string thirty_six_sentences;
    for (int s = 0; s < 36; ++s) thirty_six_sentences += "Крок. ";
    const auto dense = run_dense_case("12412412412412412412412412412402", 1024, thirty_six_sentences);
    require(dense.blocks.size() == 1024, "s124 dense all 1024 blocks covered");
    require(dense.blocks.front().granularity == holos::TimingGranularity::sentence &&
            dense.blocks.front().spans.size() == 36,
            "s124 dense preserves sentence spans on leading blocks");
    require(dense.blocks.back().granularity == holos::TimingGranularity::block &&
            dense.blocks.back().spans.empty(),
            "s124 dense downgrades overflow blocks to explicit block fallback");
}

void run_adaptive_transition_recipe_contract() {
    struct TransitionFake final : holos::Engine {
        std::string voice_, recipe_;
        TransitionFake(std::string voice, std::string recipe)
            : voice_(std::move(voice)), recipe_(std::move(recipe)) {}
        std::string_view voice() const noexcept override { return voice_; }
        std::string_view recipe() const noexcept override { return recipe_; }
        std::string_view model_id() const noexcept override { return "holos-tts"; }
        std::string_view backend() const noexcept override { return "ort-cpu"; }
        std::string_view offline_timing_granularity() const noexcept override { return "sentence"; }
        bool supports_prepared_text() const noexcept override { return true; }
        bool valid_prepared_text(std::string_view) const override { return true; }
        holos::NarrationControlSupport narration_control_support(bool) const noexcept override { return {true, true}; }
        holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
            std::array<std::int16_t, 4> pcm{120, -120, 80, -80};
            return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
        }
        holos::EngineResult synthesize_prepared(std::string_view text, float, holos::PcmSink& sink) override {
            // Emit 3,600 frames (150 ms at 24 kHz) per segment with a single sentence span.
            std::vector<std::int16_t> pcm(3600, 120);
            if (!sink.send(pcm)) return holos::EngineResult::cancelled;
            sink.emit_span(holos::TimingSpan{0, text.size(), 0, 3600});
            return holos::EngineResult::completed;
        }
    };

    auto v84_live = std::make_shared<TransitionFake>("holos-uk", "holos-fp32-speaker84-r4");
    auto v84_off = std::make_shared<TransitionFake>("holos-uk", "holos-fp32-speaker84-r4");
    auto v43_live = std::make_shared<TransitionFake>("holos-uk-speaker43", "holos-fp32-speaker43-r4");
    auto v43_off = std::make_shared<TransitionFake>("holos-uk-speaker43", "holos-fp32-speaker43-r4");
    auto vhaska_live = std::make_shared<TransitionFake>("holos-uk-haska", "holos-fp32-haska-r4");
    auto vhaska_off = std::make_shared<TransitionFake>("holos-uk-haska", "holos-fp32-haska-r4");

    holos::Gateway gw_two("127.0.0.1", 0, key, v84_live, v84_off,
                          holos::AdaptiveEngines{{v43_live}, {v43_off}});
    std::thread t_two([&] { gw_two.serve(); });
    holos::Gateway gw_three("127.0.0.1", 0, key, v84_live, v84_off,
                            holos::AdaptiveEngines{{v43_live, vhaska_live}, {v43_off, vhaska_off}});
    std::thread t_three([&] { gw_three.serve(); });
    struct StopBoth {
        holos::Gateway& a;
        std::thread& ta;
        holos::Gateway& b;
        std::thread& tb;
        ~StopBoth() { a.stop(); ta.join(); b.stop(); tb.join(); }
    } guard{gw_two, t_two, gw_three, t_three};

    const auto caps_two = nlohmann::json::parse(json_body(Client(gw_two.port(), req("/v1/capabilities")).rest()));
    const auto caps_three = nlohmann::json::parse(json_body(Client(gw_three.port(), req("/v1/capabilities")).rest()));

    // Live and non-adaptive offline recipes remain unchanged.
    require(caps_two.at("live").at("recipe") == "holos-fp32-speaker84-r4", "s126 live recipe unchanged");
    require(caps_two.at("offline").at("recipe") == "holos-fp32-speaker84-r4", "s126 non-adaptive offline recipe unchanged");
    require(caps_two.at("adaptiveVoices").at("voiceTransitionPauseMs") == 135, "s126 transition policy advertised");

    auto find_off_recipe = [](const nlohmann::json& caps, std::string_view voice) {
        for (const auto& v : caps.at("adaptiveVoices").at("offline")) {
            if (v.at("voice") == voice) return v.at("recipe").get<std::string>();
        }
        return std::string{};
    };
    const auto r84_two = find_off_recipe(caps_two, "holos-uk");
    const auto r43_two = find_off_recipe(caps_two, "holos-uk-speaker43");
    const auto r84_three = find_off_recipe(caps_three, "holos-uk");
    const auto r43_three = find_off_recipe(caps_three, "holos-uk-speaker43");

    require(r84_two == "holos-fp32-speaker84-r4-vt135" && r43_two == "holos-fp32-speaker43-r4-vt135",
            "s126 adaptive offline per-voice recipes include transition tag");
    // Unrelated catalog addition changes aggregate offlineRecipe but leaves selected per-voice recipes intact.
    require(caps_two.at("adaptiveVoices").at("offlineRecipe") != caps_three.at("adaptiveVoices").at("offlineRecipe"),
            "s126 catalog addition changes aggregate offlineRecipe");
    require(r84_two == r84_three && r43_two == r43_three,
            "s126 unrelated catalog addition preserves selected per-voice offline recipes");

    const std::string cat_recipe = caps_two.at("adaptiveVoices").at("offlineRecipe").get<std::string>();
    const std::string job_id = "12612612612612612612612612612601";

    // Stale pre-transition per-voice recipe (missing -vt135) must be rejected with 412 recipe_changed.
    const std::string stale_body = nlohmann::json{
        {"config", {{"recipe", cat_recipe}, {"speed", 1.0}, {"textMode", "reader-prepared-v1"}, {"adaptiveVoiceVersion", 1}}},
        {"chapters", nlohmann::json::array({
            {{"id", 1}, {"blocks", nlohmann::json::array({
                {{"id", 1}, {"segments", nlohmann::json::array({
                    {{"text", "Привіт"}, {"voice", "holos-uk"}, {"recipe", "holos-fp32-speaker84-r4"}},
                    {{"text", "Світ"}, {"voice", "holos-uk-speaker43"}, {"recipe", "holos-fp32-speaker43-r4"}},
                })}}
            })}}
        })},
    }.dump();
    auto stale_resp = Client(gw_two.port(),
        "PUT /v1/jobs/" + job_id + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + std::string(key) +
        "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(stale_body.size()) +
        "\r\nConnection: close\r\n\r\n" + stale_body).rest();
    status(stale_resp, 412);
    require(stale_resp.find("recipe_changed") != std::string::npos, "s126 stale pre-transition recipe returns 412");

    // Fresh adaptive save with:
    // - Block 1: mixed voices without explicit breakMs -> 135 ms (3,240 frames) gap -> 2nd voice starts at 3,600 + 3,240 = 6,840!
    // - Block 2: same voice without explicit breakMs -> 0 ms gap -> 2nd segment starts at 3,600!
    // - Block 3: mixed voices with explicit breakMs = 200 ms (4,800 frames >= 135 ms) -> 2nd voice starts at 3,600 + 4,800 = 8,400!
    const std::string fresh_body = nlohmann::json{
        {"config", {
            {"recipe", cat_recipe}, {"speed", 1.0}, {"textMode", "reader-prepared-v1"},
            {"adaptiveVoiceVersion", 1}, {"narrationControlsVersion", 1},
            {"narrationControlsRecipe", "narration-controls-v1"},
        }},
        {"chapters", nlohmann::json::array({
            {{"id", 1}, {"blocks", nlohmann::json::array({
                {{"id", 1}, {"segments", nlohmann::json::array({
                    {{"text", "Один"}, {"voice", "holos-uk"}, {"recipe", r84_two}},
                    {{"text", "Два"}, {"voice", "holos-uk-speaker43"}, {"recipe", r43_two}},
                })}},
                {{"id", 2}, {"segments", nlohmann::json::array({
                    {{"text", "Три"}, {"voice", "holos-uk"}, {"recipe", r84_two}},
                    {{"text", "Чотири"}, {"voice", "holos-uk"}, {"recipe", r84_two}},
                })}},
                {{"id", 3}, {"segments", nlohmann::json::array({
                    {{"text", "П'ять"}, {"voice", "holos-uk"}, {"recipe", r84_two}, {"narrationControl", {{"breakMs", 200}}}},
                    {{"text", "Шість"}, {"voice", "holos-uk-speaker43"}, {"recipe", r43_two}},
                })}},
            })}}
        })},
    }.dump();

    auto put1 = Client(gw_two.port(),
        "PUT /v1/jobs/" + job_id + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + std::string(key) +
        "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(fresh_body.size()) +
        "\r\nConnection: close\r\n\r\n" + fresh_body).rest();
    status(put1, 202);
    auto put2 = Client(gw_two.port(),
        "PUT /v1/jobs/" + job_id + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + std::string(key) +
        "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(fresh_body.size()) +
        "\r\nConnection: close\r\n\r\n" + fresh_body).rest();
    status(put2, 202);
    require(json_body(put1) == json_body(put2), "s126 exact-byte retry returns identical receipt");
    const auto sub_json = nlohmann::json::parse(json_body(put1));

    nlohmann::json st_json;
    for (int i = 0; i < 200; ++i) {
        auto st = Client(gw_two.port(), req("/v1/jobs/" + job_id)).rest();
        status(st, 200);
        st_json = nlohmann::json::parse(json_body(st));
        if (st_json.at("state") == "ready") break;
        std::this_thread::sleep_for(5ms);
    }
    require(st_json.at("state") == "ready", "s126 adaptive job ready");

    auto sidecar_resp = Client(gw_two.port(), req("/v1/jobs/" + job_id + "/chapters/1/chapter.wav.timing.v1.json")).rest();
    status(sidecar_resp, 200);
    const auto sidecar = holos::parse_chapter_timing_json(json_body(sidecar_resp));
    require(sidecar.has_value() && sidecar->blocks.size() == 3, "s126 sidecar has 3 blocks");
    const auto expected_seed = sub_json.at("recipe").get<std::string>() + ":" +
                               sub_json.at("requestSha256").get<std::string>() + ":" + job_id;
    require(sidecar->generation == sha256_hex(expected_seed).substr(0, 40), "s126 timing generation bound to new recipe");

    // Verify exact frame offsets:
    require(sidecar->blocks[0].spans.size() == 2 &&
            sidecar->blocks[0].spans[1].start_frame == 3600 + 3240,
            "s126 mixed voices without breakMs insert exact 135ms (3240 frames) gap");
    require(sidecar->blocks[1].spans.size() == 2 &&
            sidecar->blocks[1].spans[1].start_frame == 3600,
            "s126 same-voice control inserts 0 transition gap");
    require(sidecar->blocks[2].spans.size() == 2 &&
            sidecar->blocks[2].spans[1].start_frame == 3600 + 4800,
            "s126 explicit 200ms breakMs not inflated by transition pause");

    status(Client(gw_two.port(), delete_req("/v1/jobs/" + job_id)).rest(), 202);
}

void run_s137_http_retry_after_expiry_contract() {
    struct LargeArtifactFake final : holos::Engine {
        std::string_view voice() const noexcept override { return "holos-uk"; }
        std::string_view recipe() const noexcept override { return "holos-fp32-speaker84-r4"; }
        std::string_view backend() const noexcept override { return "fake-large"; }
        holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
            // Emit 2 MiB PCM so a socket with small SO_RCVBUF pauses mid-stream during interruption.
            std::vector<std::int16_t> chunk(65536, 123);
            for (int i = 0; i < 16; ++i) {
                if (!sink.send(chunk)) return holos::EngineResult::cancelled;
            }
            return holos::EngineResult::completed;
        }
    };

    const auto base = std::chrono::steady_clock::now();
    std::atomic<std::int64_t> offset_sec{0};
    auto engine = std::make_shared<LargeArtifactFake>();
    holos::AudioAddonEngines addons;
    addons.jobs_clock = [&]() { return base + std::chrono::seconds(offset_sec.load(std::memory_order_acquire)); };
    holos::Gateway gw("127.0.0.1", 0, key, engine, engine, {}, std::move(addons));
    std::thread srv([&] { gw.serve(); });
    struct StopGuard {
        holos::Gateway& g;
        std::thread& t;
        ~StopGuard() { g.stop(); t.join(); }
    } stop_guard{gw, srv};

    auto submit_and_wait = [&](const std::string& job_key) {
        const std::string body = R"({"config":{"recipe":"holos-fp32-speaker84-r4","speed":1.0},)"
                                 R"("chapters":[{"id":1,"blocks":[{"id":1,"text":"Привіт"}]}]})";
        const std::string put =
            "PUT /v1/jobs/" + job_key + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " +
            std::string(key) + "\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        status(Client(gw.port(), put).rest(), 202);
        for (int i = 0; i < 200; ++i) {
            auto st = Client(gw.port(), req("/v1/jobs/" + job_key)).rest();
            status(st, 200);
            if (nlohmann::json::parse(json_body(st)).at("state") == "ready") return;
            std::this_thread::sleep_for(5ms);
        }
        require(false, "s137 job did not become ready");
    };

    const std::string unconsumed_id = "13713713713713713713713713713701";
    const std::string retried_id = "13713713713713713713713713713702";
    const std::string released_id = "13713713713713713713713713713703";
    submit_and_wait(unconsumed_id);
    submit_and_wait(retried_id);
    submit_and_wait(released_id);

    auto open_partial_and_read_headers = [&](const std::string& path, std::string& out_headers) -> int {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        require(fd >= 0, "s137 socket");
        const int rcvbuf = 4096;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(gw.port());
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0, "s137 connect");
        const std::string raw_req =
            "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " +
            std::string(key) + "\r\nConnection: close\r\n\r\n";
        require(::send(fd, raw_req.data(), raw_req.size(), 0) == static_cast<ssize_t>(raw_req.size()), "s137 send");
        std::string buf_str;
        char buf[1024];
        while (buf_str.find("\r\n\r\n") == std::string::npos) {
            const auto n = ::recv(fd, buf, sizeof(buf), 0);
            require(n > 0, "s137 recv headers");
            buf_str.append(buf, static_cast<std::size_t>(n));
        }
        out_headers = buf_str.substr(0, buf_str.find("\r\n\r\n"));
        status(out_headers, 200);
        return fd;
    };

    auto extract_header = [](const std::string& headers, std::string_view name) {
        const std::string needle = std::string(name) + ": ";
        const auto pos = headers.find(needle);
        require(pos != std::string::npos, "missing header");
        const auto val_start = pos + needle.size();
        const auto end = headers.find("\r\n", val_start);
        return end == std::string::npos ? headers.substr(val_start) : headers.substr(val_start, end - val_start);
    };

    // Start partial download at +13m on retried_id and released_id.
    offset_sec.store(13 * 60, std::memory_order_release);
    std::string h_retried, h_released;
    const int fd_retried = open_partial_and_read_headers("/v1/jobs/" + retried_id + "/chapters/1/chapter.wav", h_retried);
    const int fd_released = open_partial_and_read_headers("/v1/jobs/" + released_id + "/chapters/1/chapter.wav", h_released);
    const std::string expected_wav_sha = extract_header(h_retried, "X-Holos-Content-SHA256");
    const std::string expected_wav_len = extract_header(h_retried, "Content-Length");

    // Advance past 15m deadline (+16m), then disconnect both partial transfers.
    offset_sec.store(16 * 60, std::memory_order_release);
    ::close(fd_retried);
    ::close(fd_released);
    std::this_thread::sleep_for(50ms);

    // At +17m: explicit DELETE on released_id purges it immediately.
    offset_sec.store(17 * 60, std::memory_order_release);
    status(Client(gw.port(), delete_req("/v1/jobs/" + released_id)).rest(), 202);
    status(Client(gw.port(), req("/v1/jobs/" + released_id + "/chapters/1/chapter.wav")).rest(), 404);

    // At +18m: unconsumed_id expired at 15m (404), while retried_id succeeds with identical SHA-256 & bytes!
    offset_sec.store(18 * 60, std::memory_order_release);
    status(Client(gw.port(), req("/v1/jobs/" + unconsumed_id)).rest(), 404);

    auto retry_wav = Client(gw.port(), req("/v1/jobs/" + retried_id + "/chapters/1/chapter.wav")).rest();
    status(retry_wav, 200);
    const auto sep = retry_wav.find("\r\n\r\n");
    require(sep != std::string::npos, "retry wav separator");
    const std::string retry_hdr = retry_wav.substr(0, sep);
    const std::string retry_body = retry_wav.substr(sep + 4);
    require(extract_header(retry_hdr, "Content-Length") == expected_wav_len, "s137 retry Content-Length matches");
    require(extract_header(retry_hdr, "X-Holos-Content-SHA256") == expected_wav_sha, "s137 retry SHA header matches");
    require(std::to_string(retry_body.size()) == expected_wav_len, "s137 retry body size exact");
    require(sha256_hex(retry_body) == expected_wav_sha, "s137 retry body SHA-256 exact");

    for (const std::string_view fname : {"chapter.wav.idx", "chapter.wav.ready", "chapter.wav.timing.v1.json"}) {
        auto resp = Client(gw.port(), req("/v1/jobs/" + retried_id + "/chapters/1/" + std::string(fname))).rest();
        status(resp, 200);
        const auto s2 = resp.find("\r\n\r\n");
        require(sha256_hex(resp.substr(s2 + 4)) == extract_header(resp.substr(0, s2), "X-Holos-Content-SHA256"),
                "s137 companion artifact SHA-256 matches on retry");
    }

    // After 5m retry grace elapses (+24m from t=0), retried_id expires cleanly (404).
    offset_sec.store(24 * 60, std::memory_order_release);
    status(Client(gw.port(), req("/v1/jobs/" + retried_id + "/chapters/1/chapter.wav")).rest(), 404);
}

void run_s173_mixed_holos_supertonic_timing_contract() {
    struct MixedTimingEngine final : holos::Engine {
        std::string voice_, recipe_, model_, gran_;
        int rate_;
        std::size_t frames_per_call_;
        bool multi_span_;
        MixedTimingEngine(std::string voice, std::string recipe, std::string model,
                          int rate, std::string gran, std::size_t frames, bool multi_span = false)
            : voice_(std::move(voice)), recipe_(std::move(recipe)), model_(std::move(model)),
              gran_(std::move(gran)), rate_(rate), frames_per_call_(frames), multi_span_(multi_span) {}
        std::string_view backend() const noexcept override { return "test-s173"; }
        std::string_view model_id() const noexcept override { return model_; }
        std::string_view voice() const noexcept override { return voice_; }
        std::string_view recipe() const noexcept override { return recipe_; }
        int rate() const noexcept override { return rate_; }
        std::string_view offline_timing_granularity() const noexcept override { return gran_; }
        bool supports_prepared_text() const noexcept override { return true; }
        bool valid_prepared_text(std::string_view text) const override { return !text.empty(); }
        holos::EngineResult synthesize(std::string_view text, float speed, holos::PcmSink& sink) override {
            return synthesize_prepared(text, speed, sink);
        }
        holos::EngineResult synthesize_prepared(std::string_view text, float, holos::PcmSink& sink) override {
            std::size_t u16 = 0;
            for (std::size_t i = 0; i < text.size();) {
                const unsigned char b = static_cast<unsigned char>(text[i]);
                if (b < 0x80) { ++i; ++u16; }
                else if ((b & 0xe0) == 0xc0) { i += 2; ++u16; }
                else if ((b & 0xf0) == 0xe0) { i += 3; ++u16; }
                else if ((b & 0xf8) == 0xf0) { i += 4; u16 += 2; }
                else { ++i; ++u16; }
            }
            if (multi_span_ && u16 >= 4) {
                const std::size_t half_f = frames_per_call_ / 2;
                const std::size_t half_u = u16 / 2;
                std::vector<std::int16_t> p1(half_f, 111);
                std::vector<std::int16_t> p2(frames_per_call_ - half_f, 222);
                if (!sink.send(p1)) return holos::EngineResult::cancelled;
                if (gran_ == "sentence") sink.emit_span({0, half_u, 0, half_f});
                if (!sink.send(p2)) return holos::EngineResult::cancelled;
                if (gran_ == "sentence") sink.emit_span({half_u, u16, half_f, frames_per_call_});
                return holos::EngineResult::completed;
            }
            std::vector<std::int16_t> pcm(frames_per_call_, 333);
            if (!sink.send(pcm)) return holos::EngineResult::cancelled;
            if (gran_ == "sentence") sink.emit_span({0, u16, 0, frames_per_call_});
            return holos::EngineResult::completed;
        }
    };

    auto holos24 = std::make_shared<MixedTimingEngine>(
        "holos-uk", "holos-fp32-speaker84-r4", "holos-tts", 24000, "sentence", 2400); // 100ms -> 4800 @ 48kHz
    auto st_block44 = std::make_shared<MixedTimingEngine>(
        "supertonic-3-f1", "supertonic-3-f1-uk-5step-r2", "supertonic-3", 44100, "block", 4410); // 100ms -> 4800 @ 48kHz
    auto st_sent44 = std::make_shared<MixedTimingEngine>(
        "supertonic-3-f2", "supertonic-3-f2-uk-5step-prepared-r2", "supertonic-3", 44100, "sentence", 8820, true); // 200ms -> 9600 @ 48kHz

    holos::AdaptiveEngines adaptive;
    adaptive.live = {st_block44, st_sent44};
    adaptive.offline = {st_block44, st_sent44};

    holos::Gateway gw("127.0.0.1", 0, key, holos24, holos24, std::move(adaptive));
    std::thread worker([&] { gw.serve(); });
    struct StopGuard {
        holos::Gateway& g;
        std::thread& t;
        ~StopGuard() { g.stop(); t.join(); }
    } stop{gw, worker};

    // Discover mixedVoiceCatalog (48 kHz) via x-holos-voice-catalog: mixed-pcm-v1
    const std::string cap_req =
        "GET /v1/capabilities HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + std::string(key) +
        "\r\nx-holos-voice-catalog: mixed-pcm-v1\r\nConnection: close\r\n\r\n";
    auto cap_resp = Client(gw.port(), cap_req).rest();
    status(cap_resp, 200);
    const auto caps = nlohmann::json::parse(json_body(cap_resp));
    const auto& mixed = caps.at("mixedVoiceCatalog");
    const std::string mixed_off_recipe = mixed.at("offlineRecipe").get<std::string>();
    std::string r_holos, r_st_block, r_st_sent;
    for (const auto& v : mixed.at("offline")) {
        const auto vid = v.at("voice").get<std::string>();
        const auto rec = v.at("recipe").get<std::string>();
        if (vid == "holos-uk") r_holos = rec;
        if (vid == "supertonic-3-f1") {
            r_st_block = rec;
            require(v.at("timing").at("granularity") == "block", "S173 block-only supertonic advertises block");
        }
        if (vid == "supertonic-3-f2") {
            r_st_sent = rec;
            require(v.at("timing").at("granularity") == "sentence", "S173 prepared supertonic advertises sentence");
        }
    }
    require(!r_holos.empty() && !r_st_block.empty() && !r_st_sent.empty(), "S173 mixed offline voices discovered");

    auto submit_and_fetch_timing = [&](const std::string& job_key, const nlohmann::json& body) {
        const std::string payload = body.dump();
        const std::string put_req =
            "PUT /v1/jobs/" + job_key + " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " +
            std::string(key) + "\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload;
        auto sub = Client(gw.port(), put_req).rest();
        status(sub, 202);
        for (int i = 0; i < 200; ++i) {
            auto st = Client(gw.port(), req("/v1/jobs/" + job_key)).rest();
            status(st, 200);
            auto sj = nlohmann::json::parse(json_body(st));
            if (sj.at("state") == "ready") break;
            require(sj.at("state") != "failed", "S173 mixed job failed: " + sj.dump());
            std::this_thread::sleep_for(10ms);
        }
        auto sidecar_resp = Client(gw.port(), req("/v1/jobs/" + job_key + "/chapters/1/chapter.wav.timing.v1.json")).rest();
        status(sidecar_resp, 200);
        const auto parsed = holos::parse_chapter_timing_json(json_body(sidecar_resp));
        require(parsed.has_value(), "S173 timing sidecar parses cleanly");
        return *parsed;
    };

    // Case A: Block 1 = [Holos(sentence, breakMs=250), Supertonic(block), Holos(sentence)];
    //         Block 2 = [Supertonic(block)] prose-only control.
    const auto timing_a = submit_and_fetch_timing("17300000000000000000000000000001", {
        {"config", {
            {"recipe", mixed_off_recipe},
            {"speed", 1.0},
            {"textMode", "reader-prepared-v1"},
            {"adaptiveVoiceVersion", 1},
            {"narrationControlsVersion", 1},
            {"narrationControlsRecipe", "narration-controls-v1"}
        }},
        {"chapters", nlohmann::json::array({{
            {"id", 1},
            {"blocks", nlohmann::json::array({
                {{"id", 10}, {"segments", nlohmann::json::array({
                    {{"text", "Перше речення."}, {"voice", "holos-uk"}, {"recipe", r_holos}, {"narrationControl", {{"breakMs", 250}}}},
                    {{"text", "Системне повідомлення."}, {"voice", "supertonic-3-f1"}, {"recipe", r_st_block}},
                    {{"text", "Третє речення."}, {"voice", "holos-uk"}, {"recipe", r_holos}}
                })}},
                {{"id", 20}, {"segments", nlohmann::json::array({
                    {{"text", "Лише блок."}, {"voice", "supertonic-3-f1"}, {"recipe", r_st_block}}
                })}}
            })}
        }})}
    });
    require(timing_a.sample_rate == 48000, "S173 Case A sampleRate 48000");
    require(timing_a.blocks.size() == 2, "S173 Case A has 2 blocks");

    // Block 10: Holos spans preserved across block-only Supertonic without fabricating segment 1 spans.
    const auto& b10 = timing_a.blocks[0];
    require(b10.granularity == holos::TimingGranularity::sentence, "S173 block 10 preserves sentence granularity");
    require(b10.spans.size() == 2, "S173 block 10 has exactly 2 verified Holos spans (no fabricated Supertonic span)");
    // Seg 0 (Holos): [0, 4800) @ 48kHz, followed by breakMs=250 (12000 frames >= 135ms transition).
    require(b10.spans[0].start_frame == 0 && b10.spans[0].end_frame == 4800, "S173 seg 0 Holos frames exact");
    require(b10.spans[0].utf16_start == 0 && b10.spans[0].utf16_end == 14, "S173 seg 0 Holos UTF-16 exact");
    // Seg 1 (block-only Supertonic): starts at 4800 + 12000 = 16800, 100ms resampled -> ~4800 frames, then 135ms (6480 frames) transition.
    // Seg 2 (Holos): starts after seg 1 + 6480 transition gap, strictly monotonic in frames and UTF-16!
    require(b10.spans[1].start_frame >= 16800 + 4700 + 6480, "S173 seg 2 Holos preserves break + Supertonic + 135ms transition");
    require(b10.spans[1].end_frame == b10.spans[1].start_frame + 4800, "S173 seg 2 Holos duration exact");
    require(b10.spans[1].utf16_start > b10.spans[0].utf16_end &&
            b10.spans[1].utf16_end - b10.spans[1].utf16_start == 14,
            "S173 seg 2 Holos authored UTF-16 range monotonic and exact");

    // Block 20: prose-only block engine stays block granularity with 0 spans.
    const auto& b20 = timing_a.blocks[1];
    require(b20.granularity == holos::TimingGranularity::block && b20.spans.empty(),
            "S173 prose-only block engine emits block granularity with 0 spans");

    // Case B: [Holos(sentence), Prepared Supertonic(sentence, 2 spans @ 44.1 -> 48 kHz)]
    const auto timing_b = submit_and_fetch_timing("17300000000000000000000000000002", {
        {"config", {
            {"recipe", mixed_off_recipe},
            {"speed", 1.0},
            {"textMode", "reader-prepared-v1"},
            {"adaptiveVoiceVersion", 1}
        }},
        {"chapters", nlohmann::json::array({{
            {"id", 1},
            {"blocks", nlohmann::json::array({
                {{"id", 30}, {"segments", nlohmann::json::array({
                    {{"text", "Вступ."}, {"voice", "holos-uk"}, {"recipe", r_holos}},
                    {{"text", "Перша фраза. Друга фраза."}, {"voice", "supertonic-3-f2"}, {"recipe", r_st_sent}}
                })}}
            })}
        }})}
    });
    require(timing_b.blocks.size() == 1, "S173 Case B has 1 block");
    const auto& b30 = timing_b.blocks[0];
    require(b30.granularity == holos::TimingGranularity::sentence && b30.spans.size() == 3,
            "S173 Case B preserves Holos + both 44.1->48kHz prepared Supertonic spans");
    require(b30.spans[0].start_frame == 0 && b30.spans[0].end_frame == 4800, "S173 Case B Holos span exact");
    // 135 ms @ 48 kHz = 6480 frames transition silence before Supertonic starts at 11280.
    require(b30.spans[1].start_frame == 4800 + 6480, "S173 Case B Supertonic span 1 starts after 135ms transition");
    require(b30.spans[1].end_frame > b30.spans[1].start_frame &&
            b30.spans[2].start_frame >= b30.spans[1].end_frame &&
            b30.spans[2].end_frame <= b30.speech_frames,
            "S173 Case B Supertonic 44.1->48kHz spans monotonic and bounded");
    require(b30.spans[0].utf16_end < b30.spans[1].utf16_start &&
            b30.spans[1].utf16_end <= b30.spans[2].utf16_start,
            "S173 Case B authored UTF-16 spans monotonic");
}

void run_s188_http_output_limit_batch_contract() {
    struct CatchingOverrunEngine final : holos::Engine {
        std::string_view voice() const noexcept override { return "holos-uk"; }
        std::string_view recipe() const noexcept override { return "holos-fp32-speaker84-s188"; }
        std::string_view backend() const noexcept override { return "fake-s188"; }
        holos::EngineResult synthesize(std::string_view text, float, holos::PcmSink& sink) override {
            static const std::vector<std::int16_t> small_chunk(64, 1);
            static const std::vector<std::int16_t> large_chunk(8 * 1024 * 1024, 1); // 16 MiB
            try {
                if (text == "ok") {
                    return sink.send(small_chunk) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
                }
                for (int i = 0; i < 17; ++i) {
                    if (!sink.send(large_chunk)) return holos::EngineResult::cancelled;
                }
                return holos::EngineResult::completed;
            } catch (...) {
                // Match HolosEngine::render converting sink exceptions to EngineResult::failed.
                return holos::EngineResult::failed;
            }
        }
    };

    auto engine = std::make_shared<CatchingOverrunEngine>();
    holos::Gateway gw("127.0.0.1", 0, key, engine, engine);
    std::thread srv([&] { gw.serve(); });
    struct StopGuard {
        holos::Gateway& g;
        std::thread& t;
        ~StopGuard() { g.stop(); t.join(); }
    } stop_guard{gw, srv};

    const std::string job_id = "18800000000000000000000000000001";
    const nlohmann::json body = {
        {"config", {{"recipe", engine->recipe()}, {"speed", 1.0}}},
        {"chapters", nlohmann::json::array({
            {{"id", 1}, {"blocks", nlohmann::json::array({{{"id", 1}, {"text", "ok"}}})}},
            {{"id", 2}, {"blocks", nlohmann::json::array({{{"id", 1}, {"text", "overrun"}}})}}
        })}
    };
    const auto submit = Client(gw.port(), put_req("/v1/jobs/" + job_id, body.dump())).rest();
    status(submit, 202);

    nlohmann::json terminal;
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto poll = Client(gw.port(), req("/v1/jobs/" + job_id)).rest();
        status(poll, 200);
        terminal = nlohmann::json::parse(json_body(poll));
        if (terminal.at("state") == "ready" || terminal.at("state") == "failed") break;
        std::this_thread::sleep_for(5ms);
    }
    require(terminal.at("state") == "failed", "S188 HTTP job must fail");
    require(terminal.at("failureCode") == "output_limit",
            "S188 HTTP job failureCode must be output_limit, got " + terminal.value("failureCode", "<missing>"));
    require(terminal.at("chapters").size() == 2, "S188 HTTP batch reports 2 chapters");
    require(terminal.at("chapters").at(0).at("id") == 1 && terminal.at("chapters").at(0).at("ready") == true,
            "S188 HTTP chapter 1 must remain ready");
    require(terminal.at("chapters").at(1).at("id") == 2 && terminal.at("chapters").at(1).at("ready") == false,
            "S188 HTTP chapter 2 must not be ready");
    status(Client(gw.port(), req("/v1/jobs/" + job_id + "/chapters/1/chapter.wav")).rest(), 200);
    status(Client(gw.port(), req("/v1/jobs/" + job_id + "/chapters/1/chapter.wav.ready")).rest(), 200);
    status(Client(gw.port(), req("/v1/jobs/" + job_id + "/chapters/2/chapter.wav")).rest(), 409);
    status(Client(gw.port(), req("/v1/jobs/" + job_id + "/chapters/2/chapter.wav.ready")).rest(), 409);
    status(Client(gw.port(), delete_req("/v1/jobs/" + job_id)).rest(), 202);
}

void run_s190_supertonic_live_timing_ordering_contract() {
    auto decode_chunked_body = [](const std::string& resp) {
        const auto pos = resp.find("\r\n\r\n");
        require(pos != std::string::npos, "s190 missing header terminator");
        std::string_view rem(resp.data() + pos + 4, resp.size() - (pos + 4));
        std::string out;
        while (!rem.empty()) {
            const auto crlf = rem.find("\r\n");
            require(crlf != std::string_view::npos, "s190 chunk size crlf");
            const std::size_t sz = std::stoull(std::string(rem.substr(0, crlf)), nullptr, 16);
            rem.remove_prefix(crlf + 2);
            if (sz == 0) break;
            require(rem.size() >= sz + 2, "s190 chunk payload size");
            out.append(rem.data(), sz);
            rem.remove_prefix(sz + 2);
        }
        return out;
    };
    struct ParsedLiveFrames {
        std::string audio_bytes;
        std::vector<nlohmann::json> spans;
        std::vector<std::size_t> span_audio_byte_offsets;
        std::optional<nlohmann::json> end;
    };
    auto parse_live_frames = [](const std::string& body) -> ParsedLiveFrames {
        ParsedLiveFrames res;
        std::size_t off = 0;
        while (off < body.size()) {
            require(off + 5 <= body.size(), "s190 truncated live frame header");
            const auto ftype = static_cast<std::uint8_t>(body[off]);
            const std::uint32_t flen =
                (static_cast<std::uint32_t>(static_cast<unsigned char>(body[off + 1])) << 24) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(body[off + 2])) << 16) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(body[off + 3])) << 8) |
                static_cast<std::uint32_t>(static_cast<unsigned char>(body[off + 4]));
            off += 5;
            require(off + flen <= body.size(), "s190 truncated live frame payload");
            const std::string_view pl(body.data() + off, flen);
            off += flen;
            if (ftype == holos::kLiveFrameAudio) {
                res.audio_bytes.append(pl.data(), pl.size());
            } else if (ftype == holos::kLiveFrameTimingSpan) {
                res.span_audio_byte_offsets.push_back(res.audio_bytes.size());
                res.spans.push_back(nlohmann::json::parse(pl));
            } else if (ftype == holos::kLiveFrameTimingEnd) {
                require(!res.end.has_value(), "s190 duplicate TIMING_END frame");
                res.end = nlohmann::json::parse(pl);
            } else {
                require(false, "s190 unexpected live frame type");
            }
        }
        return res;
    };

    // 1. Direct helper guards: count == 0 and non-finite sample must not emit timing or PCM.
    {
        int count_calls = 0;
        int send_calls = 0;
        std::size_t sent_samples = 0;
        holos::PcmSink sink([] { return false; }, [&](std::span<const std::int16_t> pcm) {
            ++send_calls;
            sent_samples += pcm.size();
            return true;
        });
        require(holos::emit_supertonic_float_pcm(nullptr, 0, sink, [&](std::size_t) { ++count_calls; }) ==
                holos::EngineResult::failed, "s190 zero count fails");
        require(count_calls == 0 && send_calls == 0, "s190 zero count emits no span or PCM");

        std::vector<float> bad(10000, 0.1f);
        bad[5000] = std::numeric_limits<float>::quiet_NaN();
        require(holos::emit_supertonic_float_pcm(bad.data(), bad.size(), sink, [&](std::size_t) { ++count_calls; }) ==
                holos::EngineResult::failed, "s190 NaN sample fails");
        require(count_calls == 0 && send_calls == 0, "s190 NaN sample emits no span or PCM");

        std::vector<float> ok(132300, 0.0f);
        for (std::size_t i = 0; i < ok.size(); ++i) {
            ok[i] = std::sin(static_cast<float>(i) * 0.05f) * 0.2f;
        }
        int sends_at_count = -1;
        require(holos::emit_supertonic_float_pcm(ok.data(), ok.size(), sink, [&](std::size_t n) {
                    ++count_calls;
                    sends_at_count = send_calls;
                    require(n == 132300, "s190 on_rendered_count receives exact frame count");
                }) == holos::EngineResult::completed, "s190 valid buffer succeeds");
        require(count_calls == 1 && sends_at_count == 0 && sent_samples == 132300,
                "s190 on_rendered_count fires exactly once before first PCM chunk");
    }

    // Engine matching Supertonic::synthesize_prepared's exact span planning + emit_supertonic_float_pcm loop.
    struct SupertonicPreparedFake final : holos::Engine {
        std::string voice_, recipe_, gran_;
        bool prepared_;
        SupertonicPreparedFake(std::string voice, std::string recipe, std::string gran, bool prepared)
            : voice_(std::move(voice)), recipe_(std::move(recipe)), gran_(std::move(gran)), prepared_(prepared) {}
        std::string_view backend() const noexcept override { return "supertonic-3-ort-cpu"; }
        std::string_view model_id() const noexcept override { return "supertonic-3"; }
        std::string_view voice() const noexcept override { return voice_; }
        std::string_view recipe() const noexcept override { return recipe_; }
        int rate() const noexcept override { return 44100; }
        std::string_view offline_timing_granularity() const noexcept override { return gran_; }
        bool supports_prepared_text() const noexcept override { return prepared_; }
        bool valid_prepared_text(std::string_view text) const override { return !text.empty(); }
        holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
            static const std::vector<float> wave = [] {
                std::vector<float> v(132300 * 2);
                for (std::size_t i = 0; i < v.size(); ++i) {
                    v[i] = std::sin(static_cast<float>(i) * 0.04f) * 0.25f;
                }
                return v;
            }();
            return holos::emit_supertonic_float_pcm(wave.data(), wave.size(), sink);
        }
        holos::EngineResult synthesize_prepared(std::string_view text, float speed, holos::PcmSink& sink) override {
            if (!prepared_) return holos::EngineResult::failed;
            const auto limit = static_cast<std::size_t>(std::clamp(180.f * speed, 90.f, 240.f));
            const auto spans = holos::frontend::plan_speech_spans(text, limit, true);
            require(spans.size() == 2, "s190 test text splits into 2 sentences");
            static const std::vector<float> span_wave = [] {
                std::vector<float> v(132300); // exact 3.0s at 44.1 kHz
                for (std::size_t i = 0; i < v.size(); ++i) {
                    v[i] = std::sin(static_cast<float>(i) * 0.04f) * 0.25f;
                }
                return v;
            }();
            std::uint64_t rendered_frames = 0;
            holos::PcmSink counted([&] { return sink.cancelled(); }, [&](std::span<const std::int16_t> pcm) {
                if (!sink.send(pcm)) return false;
                rendered_frames += pcm.size();
                return true;
            });
            for (std::size_t i = 0; i < spans.size(); ++i) {
                if (sink.cancelled()) return holos::EngineResult::cancelled;
                const std::uint64_t span_start = rendered_frames;
                const auto on_count = [&](std::size_t frame_count) {
                    if (frame_count > 0 && spans[i].utf16_end > spans[i].utf16_start) {
                        sink.emit_span({spans[i].utf16_start, spans[i].utf16_end,
                                        span_start, span_start + frame_count});
                    }
                };
                const auto r = holos::emit_supertonic_float_pcm(span_wave.data(), span_wave.size(), counted, on_count);
                if (r != holos::EngineResult::completed) return r;
            }
            return holos::EngineResult::completed;
        }
    };

    // Standalone 44.1 kHz Supertonic gateway (primary = prepared sentence, extra = block-only).
    auto st_sent44 = std::make_shared<SupertonicPreparedFake>(
        "supertonic-3-f2", "supertonic-3-f2-uk-5step-prepared-r2", "sentence", true);
    auto st_block44 = std::make_shared<SupertonicPreparedFake>(
        "supertonic-3-f1", "supertonic-3-f1-uk-5step-r2", "block", false);

    const std::string live_text = "Перше довге речення. Друге довге речення.";
    std::string legacy_pcm44;
    {
        holos::Gateway gw44("127.0.0.1", 0, key, st_sent44, st_sent44);
        std::thread worker([&] { gw44.serve(); });
        struct StopGuard {
            holos::Gateway& g;
            std::thread& t;
            ~StopGuard() { g.stop(); t.join(); }
        } stop{gw44, worker};

        // 2a. Unframed baseline PCM at 44.1 kHz.
        {
            const nlohmann::json body = {
                {"text", live_text},
                {"textMode", "reader-prepared-v1"}
            };
            auto resp = Client(gw44.port(), req("/v1/synthesize", body.dump())).rest();
            status(resp, 200);
            require(resp.find("X-Holos-Sample-Rate: 44100") != std::string::npos, "s190 baseline 44.1k rate");
            legacy_pcm44 = decode_chunked_body(resp);
            require(legacy_pcm44.size() == 264600 * 2, "s190 baseline 44.1k PCM byte length exact");
        }

        // 2b. Framed live timing PCM at 44.1 kHz.
        {
            const nlohmann::json body = {
                {"text", live_text},
                {"textMode", "reader-prepared-v1"},
                {"liveTimingVersion", 1}
            };
            auto resp = Client(gw44.port(), req("/v1/synthesize", body.dump())).rest();
            status(resp, 200);
            require(resp.find("X-Holos-Sample-Rate: 44100") != std::string::npos, "s190 framed 44.1k rate");
            require(resp.find("X-Holos-Timing-Granularity: sentence") != std::string::npos, "s190 framed 44.1k sentence");
            const auto frames = parse_live_frames(decode_chunked_body(resp));
            require(frames.audio_bytes == legacy_pcm44, "s190 44.1k PCM bytes unchanged");
            require(frames.spans.size() == 2 && frames.end.has_value(), "s190 44.1k emits 2 spans + TIMING_END");
            require(frames.spans[0].at("startFrame") == 0 && frames.spans[0].at("endFrame") == 132300,
                    "s190 44.1k span 0 exact");
            require(frames.spans[1].at("startFrame") == 132300 && frames.spans[1].at("endFrame") == 264600,
                    "s190 44.1k span 1 exact");
            require(frames.span_audio_byte_offsets[0] == 0, "s190 44.1k span 0 emitted before byte 0");
            require(frames.span_audio_byte_offsets[1] == 132300 * 2,
                    "s190 44.1k span 1 emitted before span 1 audio");
            for (std::size_t si = 0; si < frames.spans.size(); ++si) {
                require(frames.span_audio_byte_offsets[si] <= frames.spans[si].at("startFrame").get<std::uint64_t>() * 2,
                        "s190 #136 ordering assertion 44.1k");
            }
            require(frames.spans[0].at("utf16Start") < frames.spans[0].at("utf16End") &&
                    frames.spans[0].at("utf16End") <= frames.spans[1].at("utf16Start") &&
                    frames.spans[1].at("utf16Start") < frames.spans[1].at("utf16End"),
                    "s190 44.1k monotonic UTF-16 ranges");
            require(frames.end->at("speechFrames") == 264600 &&
                    frames.end->at("breakFrames") == 0 &&
                    frames.end->at("totalFrames") == 264600 &&
                    frames.end->at("spanCount") == 2,
                    "s190 44.1k TIMING_END totals exact");
        }

    }

    // 5. Standalone block-only control (non-prepared Supertonic voice).
    {
        holos::Gateway gw_block("127.0.0.1", 0, key, st_block44, st_block44);
        std::thread worker([&] { gw_block.serve(); });
        struct StopGuard {
            holos::Gateway& g;
            std::thread& t;
            ~StopGuard() { g.stop(); t.join(); }
        } stop{gw_block, worker};
        const nlohmann::json body = {
            {"text", live_text},
            {"liveTimingVersion", 1}
        };
        auto resp = Client(gw_block.port(), req("/v1/synthesize", body.dump())).rest();
        status(resp, 200);
        require(resp.find("X-Holos-Timing-Granularity: block") != std::string::npos,
                "s190 block-only control advertises block granularity");
        const auto frames = parse_live_frames(decode_chunked_body(resp));
        require(frames.spans.empty() && frames.end.has_value(), "s190 block-only emits 0 spans");
        require(frames.end->at("speechFrames") == 264600 && frames.end->at("spanCount") == 0,
                "s190 block-only TIMING_END exact");
    }

    // 3 & 4. Mixed 48 kHz gateway (Pcm48Engine resampling 44.1 -> 48 kHz) for PCM & Ogg Opus.
    {
        // Use a real 24 kHz primary so Gateway creates mixedVoiceCatalog (48 kHz Pcm48Engine for 44.1 kHz voices).
        struct Primary24 final : holos::Engine {
            std::string_view backend() const noexcept override { return "ort-cpu"; }
            std::string_view model_id() const noexcept override { return "holos-tts"; }
            std::string_view voice() const noexcept override { return "holos-uk"; }
            std::string_view recipe() const noexcept override { return "holos-fp32-speaker84-r4"; }
            int rate() const noexcept override { return 24000; }
            std::string_view offline_timing_granularity() const noexcept override { return "sentence"; }
            bool supports_prepared_text() const noexcept override { return true; }
            bool valid_prepared_text(std::string_view text) const override { return !text.empty(); }
            holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
                std::array<std::int16_t, 64> pcm{};
                return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
            }
            holos::EngineResult synthesize_prepared(std::string_view, float, holos::PcmSink& sink) override {
                std::array<std::int16_t, 64> pcm{};
                return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
            }
        };
        auto p24 = std::make_shared<Primary24>();
        holos::AdaptiveEngines adaptive;
        adaptive.live = {st_sent44};
        adaptive.offline = {st_sent44};
        holos::Gateway gw48("127.0.0.1", 0, key, p24, p24, std::move(adaptive));
        std::thread worker([&] { gw48.serve(); });
        struct StopGuard {
            holos::Gateway& g;
            std::thread& t;
            ~StopGuard() { g.stop(); t.join(); }
        } stop{gw48, worker};

        const std::string cap_req =
            "GET /v1/capabilities HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + std::string(key) +
            "\r\nx-holos-voice-catalog: mixed-pcm-v1\r\nConnection: close\r\n\r\n";
        auto cap_resp = Client(gw48.port(), cap_req).rest();
        status(cap_resp, 200);
        const auto caps = nlohmann::json::parse(json_body(cap_resp));
        std::string r_st_live48;
        for (const auto& v : caps.at("mixedVoiceCatalog").at("live")) {
            if (v.at("voice") == "supertonic-3-f2") {
                r_st_live48 = v.at("recipe").get<std::string>();
                require(v.at("sampleRate") == 48000, "s190 mixed live voice at 48 kHz");
            }
        }
        require(!r_st_live48.empty(), "s190 discovered mixed 48 kHz supertonic recipe");

        // 3. Mixed 48 kHz live PCM.
        {
            const nlohmann::json body = {
                {"text", live_text},
                {"voice", "supertonic-3-f2"},
                {"recipe", r_st_live48},
                {"textMode", "reader-prepared-v1"},
                {"adaptiveVoiceVersion", 1},
                {"liveTimingVersion", 1}
            };
            auto resp = Client(gw48.port(), req("/v1/synthesize", body.dump())).rest();
            status(resp, 200);
            require(resp.find("X-Holos-Sample-Rate: 48000") != std::string::npos, "s190 mixed 48k rate");
            require(resp.find("X-Holos-Timing-Granularity: sentence") != std::string::npos, "s190 mixed 48k sentence");
            const auto frames = parse_live_frames(decode_chunked_body(resp));
            require(frames.spans.size() == 2 && frames.end.has_value(), "s190 mixed 48k emits 2 spans + end");
            require(frames.spans[0].at("startFrame") == 0 && frames.spans[0].at("endFrame") == 144000,
                    "s190 mixed 48k span 0 exact");
            require(frames.spans[1].at("startFrame") == 144000 && frames.spans[1].at("endFrame") == 288000,
                    "s190 mixed 48k span 1 exact");
            require(frames.span_audio_byte_offsets[0] == 0, "s190 mixed 48k span 0 emitted before byte 0");
            require(frames.span_audio_byte_offsets[1] == 143999 * 2,
                    "s190 mixed 48k span 1 emitted at 143,999 frames (before frame 144,000)");
            for (std::size_t si = 0; si < frames.spans.size(); ++si) {
                require(frames.span_audio_byte_offsets[si] <= frames.spans[si].at("startFrame").get<std::uint64_t>() * 2,
                        "s190 #136 ordering assertion mixed 48k");
            }
            require(frames.spans[0].at("utf16Start") < frames.spans[0].at("utf16End") &&
                    frames.spans[0].at("utf16End") <= frames.spans[1].at("utf16Start") &&
                    frames.spans[1].at("utf16Start") < frames.spans[1].at("utf16End"),
                    "s190 mixed 48k monotonic UTF-16 ranges");
            require(frames.end->at("speechFrames") == 288000 &&
                    frames.end->at("breakFrames") == 0 &&
                    frames.end->at("totalFrames") == 288000 &&
                    frames.end->at("spanCount") == 2,
                    "s190 mixed 48k TIMING_END totals exact");
        }

#ifdef HOLOS_OGG_OPUS
        // 4. Mixed 48 kHz live Ogg Opus: verify span ordering + pre-skip + RFC 7845 end trimming.
        {
            const nlohmann::json body = {
                {"text", live_text},
                {"voice", "supertonic-3-f2"},
                {"recipe", r_st_live48},
                {"textMode", "reader-prepared-v1"},
                {"adaptiveVoiceVersion", 1},
                {"audioFormat", "ogg_opus"},
                {"liveTimingVersion", 1}
            };
            auto resp = Client(gw48.port(), req("/v1/synthesize", body.dump())).rest();
            status(resp, 200);
            require(resp.find("X-Holos-Sample-Rate: 48000") != std::string::npos, "s190 opus48 rate");
            require(resp.find("X-Holos-Audio-Format: ogg_opus") != std::string::npos, "s190 opus48 format");
            const auto f48 = parse_live_frames(decode_chunked_body(resp));
            require(f48.spans.size() == 2 && f48.end.has_value(), "s190 opus48 emits 2 spans + end");
            require(f48.span_audio_byte_offsets[0] == 0, "s190 opus48 span 0 before first OggS byte");
            require(f48.audio_bytes.starts_with("OggS"), "s190 opus48 valid OggS stream");
            const int pre_skip = f48.end->at("preSkip48k").get<int>();
            require(pre_skip > 0 && f48.end->at("opusOutputSampleRate") == 48000,
                    "s190 opus48 reports positive preSkip48k and 48 kHz rate");
            require(f48.end->at("speechFrames") == 288000 && f48.end->at("totalFrames") == 288000,
                    "s190 opus48 TIMING_END exact");

            auto count_decoded_opus_frames = [&](std::string_view ogg_bytes, bool require_eos,
                                                 std::uint64_t& last_granule) -> std::uint64_t {
                ogg_sync_state oy;
                ogg_sync_init(&oy);
                char* buf = ogg_sync_buffer(&oy, static_cast<long>(ogg_bytes.size()));
                std::memcpy(buf, ogg_bytes.data(), ogg_bytes.size());
                ogg_sync_wrote(&oy, static_cast<long>(ogg_bytes.size()));
                ogg_stream_state os;
                bool os_init = false;
                bool saw_eos = false;
                int err = OPUS_OK;
                OpusDecoder* dec = opus_decoder_create(48000, 1, &err);
                require(dec && err == OPUS_OK, "s190 opus decoder created");
                std::vector<opus_int16> pcm(5760);
                std::uint64_t decoded = 0;
                int packet_idx = 0;
                last_granule = 0;
                ogg_page og;
                while (ogg_sync_pageout(&oy, &og) == 1) {
                    if (!os_init) {
                        require(ogg_stream_init(&os, ogg_page_serialno(&og)) == 0, "s190 ogg stream init");
                        os_init = true;
                    }
                    ogg_stream_pagein(&os, &og);
                    ogg_packet op;
                    while (ogg_stream_packetout(&os, &op) == 1) {
                        if (packet_idx >= 2) {
                            const int n = opus_decode(dec, op.packet, static_cast<opus_int32>(op.bytes),
                                                      pcm.data(), static_cast<int>(pcm.size()), 0);
                            require(n > 0, "s190 opus decode frame");
                            decoded += static_cast<std::uint64_t>(n);
                            if (op.granulepos >= 0) last_granule = static_cast<std::uint64_t>(op.granulepos);
                            if (op.e_o_s) saw_eos = true;
                        }
                        ++packet_idx;
                    }
                }
                opus_decoder_destroy(dec);
                if (os_init) ogg_stream_clear(&os);
                ogg_sync_clear(&oy);
                if (require_eos) require(saw_eos, "s190 opus48 stream has EOS packet");
                return decoded;
            };

            std::uint64_t prefix_granule = 0;
            const auto prefix_decoded = count_decoded_opus_frames(
                std::string_view(f48.audio_bytes).substr(0, f48.span_audio_byte_offsets[1]),
                false, prefix_granule);
            const std::uint64_t prefix_trimmed = prefix_decoded > static_cast<std::uint64_t>(pre_skip)
                ? prefix_decoded - static_cast<std::uint64_t>(pre_skip)
                : 0;
            require(prefix_trimmed <= 144000,
                    "s190 opus48 span 1 precedes frame 144,000 after pre-skip (" +
                    std::to_string(prefix_trimmed) + ")");

            std::uint64_t final_granule = 0;
            const auto full_decoded = count_decoded_opus_frames(f48.audio_bytes, true, final_granule);
            require(final_granule > static_cast<std::uint64_t>(pre_skip), "s190 opus48 valid EOS granulepos");
            const auto trimmed_total = final_granule - static_cast<std::uint64_t>(pre_skip);
            require(trimmed_total == 288000,
                    "s190 opus48 trimmed EOS duration exact, got " + std::to_string(trimmed_total));
            require(full_decoded >= final_granule, "s190 opus48 decoded covers final granulepos");
        }
#endif
    }
}

int main() {
    try {
        run_contract();
        run_cancellation();
        run_connection_admission();
        run_timing_diagnostics();
        run_spool_failure_recovery();
        run_live_final_write_diagnostics();
        run_slow_delivery_and_stuck_reader();
        run_compressed_save_contract();
        run_optional_timing_publication_contract();
        run_save_segments_contract();
        run_operator_metrics_correlation();
        run_timing_sidecar_emission_contract();
        run_bounded_timing_sidecar_contract();
        run_adaptive_transition_recipe_contract();
        run_s137_http_retry_after_expiry_contract();
        run_s173_mixed_holos_supertonic_timing_contract();
        run_s188_http_output_limit_batch_contract();
        run_s190_supertonic_live_timing_ordering_contract();
        std::cout << "Gateway socket contract checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
