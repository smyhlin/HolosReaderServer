#include "holos/gateway.hpp"
#include <nlohmann/json.hpp>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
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
    std::atomic_int delay_ms = 80;
    std::string_view backend() const noexcept override { return "onnx-test"; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        const auto ms = delay_ms.load();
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

    // Save under load: submit Job 1 (rendering ~80ms), Job 2 (queued behind Job 1), Job 3 (cancelled while queued)
    const std::string save_payload = R"({"blocks":[{"id":1,"text":"SECRET_SAVE_TEXT"}]})";
    auto s1 = Client(gateway.port(), req("/v1/jobs", save_payload)).rest();
    status(s1, 202);
    auto j1 = nlohmann::json::parse(json_body(s1)).at("id").get<std::string>();

    auto s2 = Client(gateway.port(), req("/v1/jobs", save_payload)).rest();
    status(s2, 202);
    auto j2 = nlohmann::json::parse(json_body(s2)).at("id").get<std::string>();

    auto s3 = Client(gateway.port(), req("/v1/jobs", save_payload)).rest();
    status(s3, 202);
    auto j3 = nlohmann::json::parse(json_body(s3)).at("id").get<std::string>();
    auto del3 = Client(gateway.port(), delete_req("/v1/jobs/" + j3)).rest();
    status(del3, 202);

    // Wait for Job 2 to finish
    for (int i = 0; i < 200; ++i) {
        auto poll = Client(gateway.port(), req("/v1/jobs/" + j2)).rest();
        status(poll, 200);
        auto st = nlohmann::json::parse(json_body(poll)).at("state").get<std::string>();
        if (st == "ready") break;
        std::this_thread::sleep_for(10ms);
    }

    auto diag_resp = Client(gateway.port(), req("/v1/diagnostics/timings")).rest();
    status(diag_resp, 200);
    const auto raw_diag = json_body(diag_resp);
    // Privacy/sanitization check: no request text, voice IDs, job IDs, or bearer token.
    require(raw_diag.find("SECRET_BOOK_TEXT_99") == std::string::npos, "leaked play text");
    require(raw_diag.find("SECRET_SAVE_TEXT") == std::string::npos, "leaked save text");
    require(raw_diag.find(std::string(key)) == std::string::npos, "leaked token");
    require(raw_diag.find(j1) == std::string::npos && raw_diag.find(j2) == std::string::npos, "leaked job id");

    const auto diag = nlohmann::json::parse(raw_diag);
    require(diag.at("version") == 1, "diag version");
    require(diag.at("clock") == "monotonic_steady_ms", "diag clock");
    require(diag.at("firstPcmScope") == "server_pcm_callback", "diag firstPcmScope");
    const auto& events = diag.at("events");
    require(events.size() == 5, "expected 5 timing events");

    // Verify Play completed (explicitly unqueued)
    require(events[0].at("operation") == "play", "event 0 op");
    require(events[0].at("queued") == false, "play must be marked unqueued");
    require(events[0].at("outcome") == "completed", "event 0 outcome");
    require(events[0].at("queueWaitMs").get<double>() == 0.0, "play queueWaitMs");
    require(!events[0].at("serverFirstPcmMs").is_null(), "play serverFirstPcmMs");
    require(events[0].at("pcmFrames").get<std::uint64_t>() == 3, "play pcmFrames");

    // Verify Play cancelled
    require(events[1].at("operation") == "play" && events[1].at("outcome") == "cancelled", "event 1 play cancelled");

    // Verify Save events: 1 cancelled, 2 completed, with second completed Save showing queueWaitMs > 40ms
    int save_completed = 0, save_cancelled = 0;
    double max_queue_wait = 0.0;
    for (std::size_t i = 2; i < events.size(); ++i) {
        require(events[i].at("operation") == "save", "save op");
        require(events[i].at("queued") == true, "save queued flag");
        const auto outcome = events[i].at("outcome").get<std::string>();
        if (outcome == "cancelled") {
            ++save_cancelled;
        } else if (outcome == "completed") {
            ++save_completed;
            max_queue_wait = std::max(max_queue_wait, events[i].at("queueWaitMs").get<double>());
            require(events[i].at("synthesisMs").get<double>() >= 50.0, "save synthesisMs");
            require(!events[i].at("serverFirstPcmMs").is_null(), "save firstPcmMs");
        }
    }
    require(save_completed == 2 && save_cancelled == 1, "save completed/cancelled counts");
    require(max_queue_wait >= 40.0, "queued save under load must separate queueWaitMs from synthesisMs");
}
} // namespace

int main() {
    try {
        run_contract();
        run_cancellation();
        run_connection_admission();
        run_timing_diagnostics();
        std::cout << "Gateway socket contract checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
