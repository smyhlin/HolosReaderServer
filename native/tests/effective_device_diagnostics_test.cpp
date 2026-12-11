#include "holos/gateway.hpp"
#include "holos/ort_provider.hpp"
#include "holos/triton.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

constexpr std::string_view kToken = "a12-effective-device-contract-token";

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class StubEngine final : public holos::Engine {
public:
    StubEngine(std::string backend, std::string device, std::string recipe = "holos-fp32-speaker84-r4")
        : backend_(std::move(backend)), device_(std::move(device)), recipe_(std::move(recipe)) {}

    std::string_view backend() const noexcept override { return backend_; }
    std::string_view device() const noexcept override { return device_; }
    std::string_view recipe() const noexcept override { return recipe_; }

    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        const std::array<std::int16_t, 2> pcm{12, -12};
        return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }

private:
    std::string backend_;
    std::string device_;
    std::string recipe_;
};

// Engine subclass that does NOT override device(): must fall back to default "cpu".
class DefaultDeviceEngine final : public holos::Engine {
public:
    std::string_view backend() const noexcept override { return "ort-cpu"; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        const std::array<std::int16_t, 1> pcm{7};
        return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

struct HttpResponse {
    int status = 0;
    std::string body;
};

HttpResponse http_get(std::uint16_t port, std::string_view path, std::string_view auth_token = kToken) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "socket failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        throw std::runtime_error("connect failed");
    }
    std::string request = "GET " + std::string(path) + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n";
    if (!auth_token.empty()) request += "Authorization: Bearer " + std::string(auth_token) + "\r\n";
    request += "Connection: close\r\n\r\n";
    std::size_t written = 0;
    while (written < request.size()) {
        const auto n = ::send(fd, request.data() + written, request.size() - written, 0);
        if (n <= 0) {
            ::close(fd);
            throw std::runtime_error("send failed");
        }
        written += static_cast<std::size_t>(n);
    }
    std::string raw;
    char buf[4096];
    for (;;) {
        const auto n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    const auto sep = raw.find("\r\n\r\n");
    require(sep != std::string::npos, "malformed HTTP response");
    const auto status_line = raw.substr(0, raw.find("\r\n"));
    const auto sp1 = status_line.find(' ');
    require(sp1 != std::string::npos, "missing status code");
    return HttpResponse{std::stoi(status_line.substr(sp1 + 1, 3)), raw.substr(sep + 4)};
}

struct RunningGateway {
    holos::Gateway gateway;
    std::thread worker;
    RunningGateway(std::shared_ptr<holos::Engine> live,
                   std::shared_ptr<holos::Engine> offline,
                   bool timing_diagnostics)
        : gateway("127.0.0.1", 0, kToken, std::move(live), std::move(offline), {},
                  [&] {
                      holos::AudioAddonEngines addons;
                      addons.timing_diagnostics = timing_diagnostics;
                      return addons;
                  }()),
          worker([&] { gateway.serve(); }) {}
    ~RunningGateway() {
        gateway.stop();
        worker.join();
    }
};

void test_triton_runtime_labels() {
    holos::TritonRuntime triton_cpu("http://127.0.0.1:18000", false, 1, 1);
    require(triton_cpu.backend_label() == "triton-ort", "triton cpu backend label");
    require(triton_cpu.device_label() == "triton", "triton cpu device label");

    holos::TritonRuntime triton_cuda("http://127.0.0.1:18000", true, 1, 1);
    require(triton_cuda.backend_label() == "triton-ort-cuda", "triton cuda backend label");
    require(triton_cuda.device_label() == "triton-cuda", "triton cuda device label");

    holos::TritonRuntime triton_cuda_batch("http://127.0.0.1:18000", true, 4, 4);
    require(triton_cuda_batch.backend_label() == "triton-ort-cuda-batch", "triton cuda batch backend label");
    require(triton_cuda_batch.device_label() == "triton-cuda", "triton cuda batch device label");
}

void test_direct_cpu_and_auth_boundary() {
    auto live = std::make_shared<StubEngine>("ort-cpu", "cpu");
    auto offline = std::make_shared<StubEngine>("ort-cpu", "cpu");
    RunningGateway srv(live, offline, true);

    // 1. Anonymous /healthz must stay strictly minimal (status + backend only, no device or host details).
    const auto health = http_get(srv.gateway.port(), "/healthz", "");
    require(health.status == 200, "healthz status 200");
    const auto hj = nlohmann::json::parse(health.body);
    require(hj.size() == 2, "healthz must only contain status and backend");
    require(hj.at("status") == "ready", "healthz status ready");
    require(hj.at("backend") == "ort-cpu", "healthz backend ort-cpu");
    require(!hj.contains("device"), "healthz must not expose device");

    // 2. Unauthenticated operator endpoints must return 401 without leaking device.
    const auto unauth_caps = http_get(srv.gateway.port(), "/v1/capabilities", "");
    require(unauth_caps.status == 401, "unauth capabilities 401");
    require(unauth_caps.body.find("device") == std::string::npos, "unauth capabilities must not leak device");

    const auto unauth_diag = http_get(srv.gateway.port(), "/v1/diagnostics/timings", "");
    require(unauth_diag.status == 401, "unauth diagnostics 401");
    require(unauth_diag.body.find("device") == std::string::npos, "unauth diagnostics must not leak device");

    // 3. Authenticated /v1/capabilities exposes additive bounded device alongside existing fields.
    const auto caps = http_get(srv.gateway.port(), "/v1/capabilities");
    require(caps.status == 200, "auth capabilities 200");
    const auto cj = nlohmann::json::parse(caps.body);
    require(cj.at("apiVersion") == 1, "apiVersion preserved");
    require(cj.at("live").at("backend") == "ort-cpu", "live backend ort-cpu");
    require(cj.at("live").at("device") == "cpu", "live device cpu");
    require(cj.at("live").at("format") == "pcm_s16le", "live format preserved");
    require(cj.at("offline").at("backend") == "ort-cpu", "offline backend ort-cpu");
    require(cj.at("offline").at("device") == "cpu", "offline device cpu");
    require(cj.at("offline").at("cacheVersion") == 2, "offline cacheVersion preserved");

    // 4. Authenticated /v1/diagnostics/timings exposes bounded backend/device for live and offline.
    const auto diag = http_get(srv.gateway.port(), "/v1/diagnostics/timings");
    require(diag.status == 200, "auth diagnostics 200");
    const auto dj = nlohmann::json::parse(diag.body);
    require(dj.at("version") == 1, "diagnostics version 1");
    require(dj.at("backend") == "ort-cpu", "diagnostics backend ort-cpu");
    require(dj.at("device") == "cpu", "diagnostics device cpu");
    require(dj.at("offlineBackend") == "ort-cpu", "diagnostics offlineBackend ort-cpu");
    require(dj.at("offlineDevice") == "cpu", "diagnostics offlineDevice cpu");
}

void test_configured_triton_cuda() {
    auto live = std::make_shared<StubEngine>("triton-ort-cuda", "triton-cuda", "holos-fp32-speaker84-r4-triton-cuda");
    auto offline = std::make_shared<StubEngine>("triton-ort-cuda-batch", "triton-cuda", "holos-fp32-speaker84-r4-triton-cuda-batch");
    RunningGateway srv(live, offline, true);

    const auto health = http_get(srv.gateway.port(), "/healthz", "");
    require(health.status == 200, "triton healthz 200");
    const auto hj = nlohmann::json::parse(health.body);
    require(hj == nlohmann::json({{"status", "ready"}, {"backend", "triton-ort-cuda"}}), "triton healthz minimal");

    const auto caps = http_get(srv.gateway.port(), "/v1/capabilities");
    require(caps.status == 200, "triton caps 200");
    const auto cj = nlohmann::json::parse(caps.body);
    require(cj.at("live").at("backend") == "triton-ort-cuda", "triton live backend");
    require(cj.at("live").at("device") == "triton-cuda", "triton live device");
    require(cj.at("offline").at("backend") == "triton-ort-cuda-batch", "triton offline backend");
    require(cj.at("offline").at("device") == "triton-cuda", "triton offline device");

    const auto diag = http_get(srv.gateway.port(), "/v1/diagnostics/timings");
    require(diag.status == 200, "triton diag 200");
    const auto dj = nlohmann::json::parse(diag.body);
    require(dj.at("backend") == "triton-ort-cuda", "triton diag backend");
    require(dj.at("device") == "triton-cuda", "triton diag device");
    require(dj.at("offlineBackend") == "triton-ort-cuda-batch", "triton diag offlineBackend");
    require(dj.at("offlineDevice") == "triton-cuda", "triton diag offlineDevice");
}

void test_default_missing_and_sanitized_provider() {
    // Missing/empty provider spelling is rejected by parse_server_backend; default OrtProviderConfig is cpu.
    for (const std::string_view bad_backend : {"", "nonexistent-gpu"}) {
        bool threw = false;
        try {
            (void)holos::parse_server_backend(bad_backend);
        } catch (const holos::RuntimeError& e) {
            threw = (std::string_view(e.what()) == "invalid_backend");
        }
        require(threw, "missing/unknown backend must throw invalid_backend");
    }
    require(holos::describe_provider_device(holos::OrtProviderConfig{}) == "cpu", "default ORT provider device is cpu");

    // Engine without device() override defaults to "cpu" and omits offline fields when offline engine is null.
    {
        auto live = std::make_shared<DefaultDeviceEngine>();
        RunningGateway srv(live, nullptr, true);
        const auto caps = nlohmann::json::parse(http_get(srv.gateway.port(), "/v1/capabilities").body);
        require(caps.at("live").at("device") == "cpu", "default Engine::device is cpu");
        require(caps.at("offline").is_null(), "offline null when disabled");
        const auto diag = nlohmann::json::parse(http_get(srv.gateway.port(), "/v1/diagnostics/timings").body);
        require(diag.at("backend") == "ort-cpu", "default diag backend");
        require(diag.at("device") == "cpu", "default diag device");
        require(!diag.contains("offlineBackend"), "no offlineBackend when offline disabled");
        require(!diag.contains("offlineDevice"), "no offlineDevice when offline disabled");
    }

    // Untrusted/path-like/empty/oversized device labels are bounded to "unknown" so host/model paths never leak.
    for (const std::string bad : {
             std::string(""),
             std::string("/mnt/EVO870/private/voices/speaker.onnx"),
             std::string("cuda:0 host=secret"),
             std::string(80, 'a')}) {
        auto live = std::make_shared<StubEngine>("ort-cpu", bad);
        RunningGateway srv(live, nullptr, true);
        const auto caps_resp = http_get(srv.gateway.port(), "/v1/capabilities");
        require(caps_resp.body.find("/mnt/EVO870") == std::string::npos, "caps must not leak path");
        const auto caps = nlohmann::json::parse(caps_resp.body);
        require(caps.at("live").at("device") == "unknown", "bad device sanitized in capabilities");

        const auto diag_resp = http_get(srv.gateway.port(), "/v1/diagnostics/timings");
        require(diag_resp.body.find("/mnt/EVO870") == std::string::npos, "diag must not leak path");
        const auto diag = nlohmann::json::parse(diag_resp.body);
        require(diag.at("device") == "unknown", "bad device sanitized in diagnostics");
    }

    // Valid GPU device labels pass through unchanged.
    for (const auto& [backend, device] : std::array<std::pair<std::string, std::string>, 3>{
             std::pair{"ort-cuda", "cuda:0"},
             std::pair{"ort-openvino-gpu", "openvino:GPU.0"},
             std::pair{"ort-migraphx", "migraphx:0"}}) {
        auto live = std::make_shared<StubEngine>(backend, device);
        RunningGateway srv(live, nullptr, true);
        const auto caps = nlohmann::json::parse(http_get(srv.gateway.port(), "/v1/capabilities").body);
        require(caps.at("live").at("device") == device, "valid GPU device preserved in caps");
        const auto diag = nlohmann::json::parse(http_get(srv.gateway.port(), "/v1/diagnostics/timings").body);
        require(diag.at("device") == device, "valid GPU device preserved in diag");
    }
}

class AdaptiveGpuStubEngine final : public holos::Engine {
public:
    AdaptiveGpuStubEngine(std::string voice, std::string recipe, std::string backend, std::string device)
        : voice_(std::move(voice)),
          recipe_(std::move(recipe)),
          backend_(std::move(backend)),
          device_(std::move(device)) {}

    std::string_view voice() const noexcept override { return voice_; }
    std::string_view recipe() const noexcept override { return recipe_; }
    std::string_view model_id() const noexcept override { return "holos-tts"; }
    std::string_view backend() const noexcept override { return backend_; }
    std::string_view device() const noexcept override { return device_; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view) const override { return true; }

    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        const std::array<std::int16_t, 2> pcm{12, -12};
        return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }

private:
    std::string voice_;
    std::string recipe_;
    std::string backend_;
    std::string device_;
};

void test_adaptive_offline_preserves_gpu_device() {
    auto live = std::make_shared<AdaptiveGpuStubEngine>("holos-uk", "holos-fp32-speaker84-r4", "ort-cuda", "cuda:0");
    auto offline = std::make_shared<AdaptiveGpuStubEngine>("holos-uk", "holos-fp32-speaker84-r4", "ort-cuda", "cuda:0");
    holos::AdaptiveEngines adaptive;
    adaptive.live.push_back(std::make_shared<AdaptiveGpuStubEngine>(
        "holos-uk-speaker43", "holos-fp32-speaker43-r4", "ort-cuda", "cuda:0"));
    adaptive.offline.push_back(std::make_shared<AdaptiveGpuStubEngine>(
        "holos-uk-speaker43", "holos-fp32-speaker43-r4", "ort-cuda", "cuda:0"));

    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    holos::Gateway gateway("127.0.0.1", 0, kToken, live, offline, std::move(adaptive), std::move(addons));
    std::thread worker([&] { gateway.serve(); });
    struct Guard {
        holos::Gateway& gw;
        std::thread& t;
        ~Guard() {
            gw.stop();
            t.join();
        }
    } guard{gateway, worker};

    const auto caps = nlohmann::json::parse(http_get(gateway.port(), "/v1/capabilities").body);
    require(caps.at("offline").at("device") == "cuda:0", "offline device preserved");
    const auto& adv_live = caps.at("adaptiveVoices").at("live");
    const auto& adv_off = caps.at("adaptiveVoices").at("offline");
    require(adv_live.size() == 2 && adv_off.size() == 2, "adaptive live/offline entry count");
    for (const auto& entry : adv_live) {
        require(entry.at("device") == "cuda:0", "adaptive live entry preserves GPU device");
    }
    for (const auto& entry : adv_off) {
        require(entry.at("device") == "cuda:0",
                "AdaptiveOfflineVoiceEngine preserves wrapped GPU device");
    }
}

} // namespace

int main() {
    test_triton_runtime_labels();
    test_direct_cpu_and_auth_boundary();
    test_configured_triton_cuda();
    test_default_missing_and_sanitized_provider();
    test_adaptive_offline_preserves_gpu_device();
    std::cout << "Effective device diagnostics & auth boundary contract checks passed\n";
    return 0;
}
