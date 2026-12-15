#include "holos/gateway.hpp"
#include "holos/ort_provider.hpp"
#include "holos/recipe_identity.hpp"

#include <nlohmann/json.hpp>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr std::string_view kToken = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
constexpr std::string_view kPrivateVoice = "holos-private-0123456789abcdef0123456789abcdef";
constexpr std::string_view kPrivateBase =
    "holos-custom-0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

void require(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error(std::string(reason));
}

bool valid_adaptive_id(std::string_view id) {
    constexpr std::string_view allowed = "abcdefghijklmnopqrstuvwxyz0123456789-_.";
    return !id.empty() && id.size() <= 96 && id.find_first_not_of(allowed) == id.npos;
}

class ContractEngine final : public holos::Engine {
    std::string voice_;
    std::string recipe_;
    std::string backend_;
    int rate_;
public:
    ContractEngine(holos::HolosPreset preset, std::string_view backend, bool stress, bool flash, bool int8 = false)
        : voice_(holos::holos_voice_id(preset)),
          recipe_(holos::holos_preset_recipe(preset, backend, stress, flash, int8)),
          backend_(holos::canonical_holos_backend(backend)),
          rate_(flash ? 48000 : holos::sample_rate) {}

    ContractEngine(bool flash, bool int8)
        : voice_(kPrivateVoice),
          recipe_(holos::holos_private_voice_recipe(kPrivateBase, "ort-cpu", flash, int8)),
          backend_("ort-cpu"), rate_(flash ? 48000 : holos::sample_rate) {}

    std::string_view voice() const noexcept override { return voice_; }
    std::string_view recipe() const noexcept override { return recipe_; }
    std::string_view model_id() const noexcept override { return "holos-tts"; }
    std::string_view backend() const noexcept override { return backend_; }
    int rate() const noexcept override { return rate_; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view) const override { return true; }

    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        return sink.send(std::array<std::int16_t, 4>{120, -120, 80, -80})
            ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
    holos::EngineResult synthesize_prepared(std::string_view, float, holos::PcmSink& sink) override {
        return sink.send(std::array<std::int16_t, 4>{120, -120, 80, -80})
            ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

struct HttpResponse {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpResponse http_request(std::uint16_t port, std::string_view method, std::string_view path,
                          std::string_view body = {}, std::string_view extra_headers = {}) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "socket");
    timeval timeout{3, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect");

    std::string req;
    req += std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n";
    req += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
    req += "Authorization: Bearer " + std::string(kToken) + "\r\n";
    req += extra_headers;
    if (!body.empty()) {
        req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req += body;

    std::size_t sent = 0;
    while (sent < req.size()) {
        const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
        require(n > 0, "send");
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

    const auto split = raw.find("\r\n\r\n");
    require(split != std::string::npos, "http header terminator");
    HttpResponse res;
    res.headers = raw.substr(0, split);
    res.body = raw.substr(split + 4);
    const auto sp1 = res.headers.find(' ');
    require(sp1 != std::string::npos, "http status line");
    res.status = std::stoi(res.headers.substr(sp1 + 1, 3));
    return res;
}

std::string header_value(std::string_view headers, std::string_view name) {
    std::size_t pos = 0;
    while (pos < headers.size()) {
        const auto end = headers.find("\r\n", pos);
        const auto line = headers.substr(pos, end == std::string_view::npos ? headers.size() - pos : end - pos);
        if (line.size() > name.size() + 1 && line.substr(0, name.size()) == name && line[name.size()] == ':') {
            auto val = line.substr(name.size() + 1);
            while (!val.empty() && val.front() == ' ') val.remove_prefix(1);
            return std::string(val);
        }
        if (end == std::string_view::npos) break;
        pos = end + 2;
    }
    return {};
}

struct TestGateway {
    holos::Gateway gateway;
    std::thread worker;

    TestGateway(std::string_view live_backend, std::string_view offline_backend)
        : gateway("127.0.0.1", 0, kToken,
                  std::make_shared<ContractEngine>(holos::HolosPreset::speaker84, live_backend, false, false),
                  std::make_shared<ContractEngine>(holos::HolosPreset::speaker84, offline_backend, false, false),
                  holos::AdaptiveEngines{
                      {std::make_shared<ContractEngine>(holos::HolosPreset::speaker43, live_backend, false, false),
                       std::make_shared<ContractEngine>(holos::HolosPreset::haska, live_backend, false, false)},
                      {std::make_shared<ContractEngine>(holos::HolosPreset::speaker43, offline_backend, false, false),
                       std::make_shared<ContractEngine>(holos::HolosPreset::haska, offline_backend, false, false)},
                  },
                  make_addons(live_backend, offline_backend)),
          worker([this] { gateway.serve(); }) {}

    // Inject the same fixed enrollment into both catalogs without loading the encoder.
    struct Enrollment { bool int8; bool extra = false; };
    explicit TestGateway(Enrollment options)
        : gateway("127.0.0.1", 0, kToken,
                  cpu_primary(false, options.int8), cpu_primary(false, options.int8),
                  private_catalog(options, false), private_addons(options)),
          worker([this] { gateway.serve(); }) {}

    static std::shared_ptr<ContractEngine> cpu_primary(bool flash, bool int8) {
        return std::make_shared<ContractEngine>(holos::HolosPreset::speaker84, "ort-cpu", false, flash, int8);
    }

    static holos::AdaptiveEngines private_catalog(Enrollment options, bool flash) {
        holos::AdaptiveEngines catalog;
        for (auto* entries : {&catalog.live, &catalog.offline}) {
            entries->push_back(std::make_shared<ContractEngine>(flash, options.int8));
            if (options.extra) entries->push_back(std::make_shared<ContractEngine>(
                holos::HolosPreset::speaker43, "ort-cpu", false, flash, options.int8));
        }
        return catalog;
    }

    static holos::AudioAddonEngines private_addons(Enrollment options) {
        holos::AudioAddonEngines addons;
        addons.flash_live = cpu_primary(true, options.int8);
        addons.flash_offline = cpu_primary(true, options.int8);
        addons.flash_adaptive = private_catalog(options, true);
        return addons;
    }

    ~TestGateway() {
        gateway.stop();
        worker.join();
    }

    static holos::AudioAddonEngines make_addons(std::string_view live_backend, std::string_view offline_backend) {
        holos::AudioAddonEngines addons;
        addons.flash_live = std::make_shared<ContractEngine>(holos::HolosPreset::speaker84, live_backend, false, true);
        addons.flash_offline = std::make_shared<ContractEngine>(holos::HolosPreset::speaker84, offline_backend, false, true);
        addons.flash_adaptive.live = {
            std::make_shared<ContractEngine>(holos::HolosPreset::speaker43, live_backend, false, true),
            std::make_shared<ContractEngine>(holos::HolosPreset::haska, live_backend, false, true),
        };
        addons.flash_adaptive.offline = {
            std::make_shared<ContractEngine>(holos::HolosPreset::speaker43, offline_backend, false, true),
            std::make_shared<ContractEngine>(holos::HolosPreset::haska, offline_backend, false, true),
        };
        return addons;
    }
};

void test_alias_equivalence() {
    const std::pair<std::string_view, std::string_view> alias_pairs[] = {
        {"", "ort-cpu"},
        {"cpu", "ort-cpu"},
        {"cuda", "ort-cuda"},
        {"openvino-gpu", "ort-openvino-gpu"},
        {"migraphx", "ort-migraphx"},
        {"triton", "triton-ort"},
        {"triton-cuda", "triton-ort-cuda"},
    };
    for (const auto& [alias, canonical] : alias_pairs) {
        require(holos::canonical_holos_backend(alias) == canonical,
                "canonical_holos_backend mismatch for alias " + std::string(alias));
        for (const auto preset : {holos::HolosPreset::speaker84, holos::HolosPreset::speaker43, holos::HolosPreset::haska}) {
            for (const bool stress : {false, true}) {
                for (const bool flash : {false, true}) {
                    if (stress && flash) continue;
                    require(holos::holos_preset_recipe(preset, alias, stress, flash) ==
                            holos::holos_preset_recipe(preset, canonical, stress, flash),
                            "preset recipe alias mismatch for " + std::string(alias));
                }
            }
        }
        for (const bool flash : {false, true}) {
            require(holos::holos_private_voice_recipe(kPrivateBase, alias, flash) ==
                    holos::holos_private_voice_recipe(kPrivateBase, canonical, flash),
                    "private recipe alias mismatch for " + std::string(alias));
        }
    }

    // Unknown backends must fail fast rather than silently reusing CPU or -cu recipes.
    for (const std::string_view bad : {"directml", "rocm", "unknown-gpu"}) {
        bool threw = false;
        try {
            (void)holos::canonical_holos_backend(bad);
        } catch (const holos::RuntimeError& e) {
            threw = std::string_view(e.what()) == "unsupported_recipe_backend";
        }
        require(threw, "unknown backend must throw unsupported_recipe_backend: " + std::string(bad));
    }
}

void test_established_keys_preserved() {
    // Established CPU keys (must remain byte-for-byte identical for client cache compatibility)
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "ort-cpu", false, false) ==
            "holos-fp32-speaker84-r4", "cpu primary recipe");
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "ort-cpu", true, false) ==
            "holos-fp32-speaker84-stress-r4", "cpu stress recipe");
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "ort-cpu", false, true) ==
            "holos-fp32-speaker84-flashsr-pcm16-r3", "cpu flashsr recipe");
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker43, "ort-cpu", false, false) ==
            "holos-fp32-speaker43-r4", "cpu speaker43 recipe");
    require(holos::holos_preset_recipe(holos::HolosPreset::haska, "ort-cpu", false, false) ==
            "holos-fp32-haska-r4", "cpu haska recipe");
    require(holos::holos_private_voice_recipe(kPrivateBase, "ort-cpu", false) ==
            std::string(kPrivateBase) + "-fp32-r4", "cpu private dry recipe");
    require(holos::holos_private_voice_recipe(kPrivateBase, "ort-cpu", true) ==
            std::string(kPrivateBase) + "-flash-fp32-r3", "cpu private flash recipe");

    // Established Triton CPU keys
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "triton-ort", false, false) ==
            "holos-fp32-speaker84-triton-r4", "triton cpu recipe");
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "triton-ort", true, false) ==
            "holos-fp32-speaker84-triton-stress-r4", "triton cpu stress recipe");

    // Established Triton CUDA & CUDA-batch keys
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "triton-ort-cuda", false, false) ==
            "holos-fp32-speaker84-r4-triton-cuda", "triton-cuda primary recipe");
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "triton-ort-cuda", false, true) ==
            "holos-fp32-speaker84-flashsr-pcm16-r3-triton-cuda", "triton-cuda flash recipe");
    require(holos::holos_private_voice_recipe(kPrivateBase, "triton-ort-cuda", false) ==
            std::string(kPrivateBase) + "-cu24-r4", "triton-cuda private dry recipe");
    require(holos::holos_private_voice_recipe(kPrivateBase, "triton-ort-cuda", true) ==
            std::string(kPrivateBase) + "-cu48-r3", "triton-cuda private flash recipe");

    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "triton-ort-cuda-batch", false, false) ==
            "holos-fp32-speaker84-r4-triton-cuda-batch", "triton-cuda-batch primary recipe");
    require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, "triton-ort-cuda-batch", false, true) ==
            "holos-fp32-speaker84-flashsr-pcm16-r3-triton-cuda-batch", "triton-cuda-batch flash recipe");
    require(holos::holos_private_voice_recipe(kPrivateBase, "triton-ort-cuda-batch", false) ==
            std::string(kPrivateBase) + "-cub24-r4", "triton-cuda-batch private dry recipe");
    require(holos::holos_private_voice_recipe(kPrivateBase, "triton-ort-cuda-batch", true) ==
            std::string(kPrivateBase) + "-cub48-r3", "triton-cuda-batch private flash recipe");
}

void test_distinct_runtimes_and_private_caps() {
    const std::vector<std::string_view> runtimes = {
        "ort-cpu",
        "triton-ort",
        "triton-ort-cuda",
        "triton-ort-cuda-batch",
        "ort-cuda",
        "ort-openvino-gpu",
        "ort-migraphx",
    };

    for (const auto preset : {holos::HolosPreset::speaker84, holos::HolosPreset::speaker43, holos::HolosPreset::haska}) {
        for (const bool flash : {false, true}) {
            std::set<std::string> seen;
            for (const auto rt : runtimes) {
                const auto r = holos::holos_preset_recipe(preset, rt, false, flash);
                require(valid_adaptive_id(r), "preset recipe must satisfy adaptive ID rules: " + r);
                if (!flash) {
                    require(valid_adaptive_id(r + "-pcm48-r1"),
                            "preset mixed-rate recipe must stay within 96-byte cap: " + r);
                }
                require(seen.insert(r).second, "duplicate preset recipe across runtimes: " + r);
            }
        }
    }

    // Private voices: distinct per runtime, never "-cu" for non-CUDA runtimes, and <= 96 bytes even with -pcm48-r1.
    for (const bool flash : {false, true}) {
        std::set<std::string> seen;
        for (const auto rt : runtimes) {
            const auto r = holos::holos_private_voice_recipe(kPrivateBase, rt, flash);
            require(valid_adaptive_id(r), "private recipe must satisfy adaptive ID rules: " + r);
            if (!flash) {
                require(valid_adaptive_id(r + "-pcm48-r1"),
                        "private mixed-rate recipe must stay within 96-byte cap: " + r + " (len=" +
                        std::to_string(r.size() + 9) + ")");
            }
            require(seen.insert(r).second, "duplicate private recipe across runtimes: " + r);

            if (rt == "ort-openvino-gpu" || rt == "ort-migraphx" || rt == "triton-ort") {
                const auto suffix = std::string_view(r).substr(kPrivateBase.size());
                require(suffix.find("-cu") == std::string_view::npos,
                        "non-CUDA private voice must never carry -cu suffix: " + r);
            }
        }
    }

    // Verify local ORT GPU recipes do not reuse CPU recipe IDs.
    const auto cpu_primary = holos::holos_preset_recipe(holos::HolosPreset::speaker84, "ort-cpu", false, false);
    for (const std::string_view local_gpu : {"ort-cuda", "ort-openvino-gpu", "ort-migraphx"}) {
        require(holos::holos_preset_recipe(holos::HolosPreset::speaker84, local_gpu, false, false) != cpu_primary,
                "local GPU must not reuse CPU recipe: " + std::string(local_gpu));
    }
}

void test_private_precision_switch() {
    using Json = nlohmann::json;
    using Enrollment = TestGateway::Enrollment;
    TestGateway fp32(Enrollment{.int8 = false}), int8(Enrollment{.int8 = true});
    TestGateway expanded(Enrollment{.int8 = true, .extra = true});
    const auto catalog = [](const TestGateway& fixture) {
        return Json::parse(http_request(fixture.gateway.port(), "GET", "/v1/capabilities").body).at("adaptiveVoices");
    };
    const auto before = catalog(fp32), current = catalog(int8), added = catalog(expanded);
    const auto recipe = [](const Json& profile, const char* operation) {
        for (const auto& entry : profile.at(operation))
            if (entry.at("voice") == kPrivateVoice) return entry.at("recipe").get<std::string>();
        throw std::runtime_error("missing private descriptor");
    };
    for (bool flash : {false, true}) {
        const auto profile = [flash](const Json& voices) -> const Json& {
            return flash ? voices.at("audioAddons").at(0) : voices;
        };
        const auto& active = profile(current);
        const auto old_live = recipe(profile(before), "live"), live = recipe(active, "live");
        const auto old_save = recipe(profile(before), "offline"), save = recipe(active, "offline");
        require(live == std::string(kPrivateBase) + (flash ? "-flash-int8-r3" : "-int8-r4"),
                "INT8 live precision");
        require(old_live != live && old_save != save && save == live + "-vt135", "private precision identity");
        require(recipe(profile(added), "offline") == save, "unrelated voice changed private Save recipe");

        Json config{{"speed", 1.0}, {"textMode", "reader-prepared-v1"}, {"adaptiveVoiceVersion", 1}};
        if (flash) {
            config["audioAddonVersion"] = 1;
            config["audioAddons"] = Json::array({"flashsr"});
        }
        Json request = config;
        request.update(Json{{"text", "Привіт!"}, {"voice", kPrivateVoice}, {"recipe", old_live}});
        const auto port = int8.gateway.port();
        const auto stale = http_request(port, "POST", "/v1/synthesize", request.dump());
        require(stale.status == 412 && Json::parse(stale.body).at("error") == "recipe_changed", "stale private live");
        request["recipe"] = live;
        const auto fresh = http_request(port, "POST", "/v1/synthesize", request.dump());
        require(fresh.status == 200 && header_value(fresh.headers, "X-Holos-Recipe") == live, "fresh private live");

        // Keep the aggregate recipe current: only the selected segment is stale.
        config["recipe"] = active.at("offlineRecipe");
        const auto submit = [&](const std::string& selected, char key) {
            const Json segment{{"text", "Привіт!"}, {"voice", kPrivateVoice}, {"recipe", selected}};
            const Json block{{"id", 1}, {"segments", Json::array({segment})}};
            const Json chapter{{"id", 1}, {"blocks", Json::array({block})}};
            const Json job{{"config", config}, {"chapters", Json::array({chapter})}};
            return http_request(port, "PUT", "/v1/jobs/" + std::string(32, key), job.dump());
        };
        const auto rejected = submit(old_save, flash ? 'a' : 'b');
        require(rejected.status == 412 && Json::parse(rejected.body).at("error") == "recipe_changed",
                "stale private Save");
        require(submit(save, flash ? 'c' : 'd').status == 202, "fresh private Save");
    }
}

void test_gateway_voice_provider_and_cache_contract() {
    using Json = nlohmann::json;

    // 1. CPU alias ("cpu" vs "ort-cpu") produces identical capabilities & offline cache keys.
    TestGateway cpu_alias("cpu", "cpu");
    TestGateway cpu_canonical("ort-cpu", "ort-cpu");

    const auto cap_alias = Json::parse(http_request(cpu_alias.gateway.port(), "GET", "/v1/capabilities").body);
    const auto cap_canon = Json::parse(http_request(cpu_canonical.gateway.port(), "GET", "/v1/capabilities").body);
    require(cap_alias["live"]["backend"] == "ort-cpu", "cpu alias live backend");
    require(cap_alias["live"]["recipe"] == "holos-fp32-speaker84-r4", "cpu alias live recipe");
    require(cap_alias["live"]["recipe"] == cap_canon["live"]["recipe"], "cpu alias vs canonical live recipe");
    require(cap_alias["offline"]["recipe"] == cap_canon["offline"]["recipe"], "cpu alias vs canonical offline recipe");
    require(cap_alias["adaptiveVoices"]["offlineRecipe"] == cap_canon["adaptiveVoices"]["offlineRecipe"],
            "cpu alias vs canonical adaptive offlineRecipe");
    require(cap_alias["adaptiveVoices"]["audioAddons"][0]["offlineRecipe"] ==
            cap_canon["adaptiveVoices"]["audioAddons"][0]["offlineRecipe"],
            "cpu alias vs canonical flash adaptive offlineRecipe");

    // 2. OpenVINO GPU live + offline (mirrors main.cpp local GPU server layout with FlashSR).
    TestGateway ov_live("openvino-gpu", "openvino-gpu");
    const auto health_ov = Json::parse(http_request(ov_live.gateway.port(), "GET", "/healthz").body);
    require(health_ov["backend"] == "ort-openvino-gpu", "/healthz must report ort-openvino-gpu");

    const auto cap_ov = Json::parse(http_request(ov_live.gateway.port(), "GET", "/v1/capabilities").body);
    require(cap_ov["live"]["backend"] == "ort-openvino-gpu", "ov live primary backend");
    require(cap_ov["live"]["recipe"] == "holos-fp32-speaker84-r4-ort-openvino-gpu", "ov live primary recipe");
    require(cap_ov["offline"]["backend"] == "ort-openvino-gpu", "ov offline worker backend matches OpenVINO runtime");
    require(cap_ov["offline"]["recipe"] == "holos-fp32-speaker84-r4-ort-openvino-gpu", "ov offline worker recipe matches OpenVINO runtime");
    require(cap_ov["adaptiveVoices"]["offlineRecipe"] != cap_canon["adaptiveVoices"]["offlineRecipe"],
            "ov offline adaptive cache key must differ from cpu offline adaptive cache key");

    // Every live adaptive voice & live FlashSR voice must advertise ort-openvino-gpu (never leaked ort-cpu).
    for (const auto& entry : cap_ov["adaptiveVoices"]["live"]) {
        require(entry["backend"] == "ort-openvino-gpu", "ov adaptive live backend");
        require(entry["recipe"].get<std::string>().ends_with("-ort-openvino-gpu"), "ov adaptive live recipe");
    }
    require(cap_ov["audioAddons"]["live"][0]["backend"] == "ort-openvino-gpu", "ov flashsr live backend");
    require(cap_ov["audioAddons"]["live"][0]["recipe"] == "holos-fp32-speaker84-flashsr-pcm16-r3-ort-openvino-gpu",
            "ov flashsr live recipe");
    for (const auto& entry : cap_ov["adaptiveVoices"]["audioAddons"][0]["live"]) {
        require(entry["backend"] == "ort-openvino-gpu", "ov flashsr adaptive live backend");
        require(entry["recipe"].get<std::string>().ends_with("-ort-openvino-gpu"), "ov flashsr adaptive live recipe");
    }

    // Prepared live synthesis echoes exact provider recipe and rejects stale CPU recipe with 412.
    {
        const Json req{
            {"text", "Привіт!"},
            {"speed", 1.0},
            {"textMode", "reader-prepared-v1"},
            {"adaptiveVoiceVersion", 1},
            {"voice", "holos-uk-speaker43"},
            {"recipe", "holos-fp32-speaker43-r4-ort-openvino-gpu"},
        };
        const auto ok = http_request(ov_live.gateway.port(), "POST", "/v1/synthesize", req.dump());
        require(ok.status == 200, "ov alternate prepared synthesis 200");
        require(header_value(ok.headers, "X-Holos-Recipe") == "holos-fp32-speaker43-r4-ort-openvino-gpu",
                "ov alternate X-Holos-Recipe header");
        require(header_value(ok.headers, "X-Holos-Voice") == "holos-uk-speaker43",
                "ov alternate X-Holos-Voice header");

        // Backward-compatible cache invalidation: stale CPU recipe rejected with 412 recipe_changed.
        Json stale = req;
        stale["recipe"] = "holos-fp32-speaker43-r4";
        const auto rejected = http_request(ov_live.gateway.port(), "POST", "/v1/synthesize", stale.dump());
        require(rejected.status == 412, "stale CPU recipe on OpenVINO live must return 412");
        require(Json::parse(rejected.body)["error"] == "recipe_changed", "stale recipe error code");
    }

    // 3. MIGraphX on both live & offline verifies distinct offline cache keys and job receipts.
    TestGateway mgx_both("migraphx", "migraphx");
    const auto cap_mgx = Json::parse(http_request(mgx_both.gateway.port(), "GET", "/v1/capabilities").body);
    require(cap_mgx["offline"]["backend"] == "ort-migraphx", "mgx offline backend");
    require(cap_mgx["offline"]["recipe"] == "holos-fp32-speaker84-r4-ort-migraphx", "mgx offline recipe");
    require(cap_mgx["adaptiveVoices"]["offlineRecipe"] != cap_canon["adaptiveVoices"]["offlineRecipe"],
            "mgx offline adaptive cache key must differ from cpu offline adaptive cache key");
    require(cap_mgx["adaptiveVoices"]["audioAddons"][0]["offlineRecipe"] !=
            cap_canon["adaptiveVoices"]["audioAddons"][0]["offlineRecipe"],
            "mgx flash offline adaptive cache key must differ from cpu flash offline adaptive cache key");

    // Keyed offline job rejects CPU recipe with 412, and accepts MIGraphX recipe with truthful receipt.
    {
        const Json stale_job{
            {"config", {{"recipe", "holos-fp32-speaker84-r4"}, {"speed", 1.0}, {"textMode", "reader-prepared-v1"}}},
            {"blocks", Json::array({{{"id", 1}, {"text", "Привіт!"}}})},
        };
        const auto rejected = http_request(mgx_both.gateway.port(), "PUT",
                                           "/v1/jobs/0123456789abcdef0123456789abcdef", stale_job.dump());
        require(rejected.status == 412, "stale CPU recipe on MIGraphX job must return 412");

        const Json good_job{
            {"config", {{"recipe", "holos-fp32-speaker84-r4-ort-migraphx"}, {"speed", 1.0}, {"textMode", "reader-prepared-v1"}}},
            {"blocks", Json::array({{{"id", 1}, {"text", "Привіт!"}}})},
        };
        const auto accepted = http_request(mgx_both.gateway.port(), "PUT",
                                           "/v1/jobs/fedcba9876543210fedcba9876543210", good_job.dump());
        require(accepted.status == 202, "MIGraphX keyed job must return 202");
        const auto receipt = Json::parse(accepted.body);
        require(receipt["recipe"] == "holos-fp32-speaker84-r4-ort-migraphx", "job submit receipt echoes MIGraphX recipe");
        require(receipt["textMode"] == "reader-prepared-v1", "job submit receipt echoes textMode");

        const auto status = http_request(mgx_both.gateway.port(), "GET",
                                         "/v1/jobs/fedcba9876543210fedcba9876543210");
        require(status.status == 200, "MIGraphX job status 200");
        require(Json::parse(status.body)["recipe"] == "holos-fp32-speaker84-r4-ort-migraphx",
                "job status receipt echoes MIGraphX recipe");
    }
}

} // namespace

int main() {
    try {
        test_alias_equivalence();
        test_established_keys_preserved();
        test_distinct_runtimes_and_private_caps();
        test_private_precision_switch();
        test_gateway_voice_provider_and_cache_contract();
        {
            require(holos::adaptive_offline_transition_tag == "-vt135", "S166 transition tag is -vt135");
            const auto r84 = holos::holos_preset_recipe(holos::HolosPreset::speaker84, "ort-cpu", false, false, false);
            const auto r43 = holos::holos_preset_recipe(holos::HolosPreset::speaker43, "ort-cpu", false, false, false);
            require(r84 == "holos-fp32-speaker84-r4", "S166 speaker84 live/offline recipe is r4");
            require(r43 == "holos-fp32-speaker43-r4", "S166 speaker43 live/offline recipe is r4");
            require(holos::adaptive_offline_voice_recipe(r84) == "holos-fp32-speaker84-r4-vt135",
                    "S166 speaker84 adaptive offline recipe appends -vt135");
            require(holos::adaptive_offline_voice_recipe(r43) == "holos-fp32-speaker43-r4-vt135",
                    "S166 speaker43 adaptive offline recipe appends -vt135");
            require(holos::adaptive_offline_voice_recipe("holos-fp32-speaker84-r4-vt135") ==
                        "holos-fp32-speaker84-r4-vt135",
                    "S166 adaptive_offline_voice_recipe is idempotent");
        }
        std::cout << "Voice provider & recipe identity contract checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
