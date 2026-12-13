#include "holos/gateway.hpp"
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
};

class LifecycleEngine final : public holos::Engine {
    std::string recipe_;
    std::int16_t sample_value_;
    Gate* gate_;
    std::string voice_;
    int rate_;
public:
    std::atomic<int> calls{0};
    LifecycleEngine(std::string recipe, std::int16_t sample_value, Gate* gate = nullptr,
                    std::string_view voice = holos::voice_id, int rate = holos::sample_rate)
        : recipe_(std::move(recipe)), sample_value_(sample_value), gate_(gate), voice_(voice), rate_(rate) {}
    std::string_view recipe() const noexcept override { return recipe_; }
    std::string_view voice() const noexcept override { return voice_; }
    std::string_view model_id() const noexcept override { return "fixture"; }
    int rate() const noexcept override { return rate_; }
    std::string_view backend() const noexcept override { return "test-lifecycle"; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view text) const override { return !text.empty(); }
    holos::EngineResult synthesize_prepared(std::string_view text, float speed, holos::PcmSink& sink) override {
        return synthesize(text, speed, sink);
    }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        calls.fetch_add(1, std::memory_order_relaxed);
        if (gate_) {
            std::unique_lock lock(gate_->mu);
            gate_->entered = true;
            gate_->cv.notify_all();
            gate_->cv.wait(lock, [&] { return gate_->release || sink.cancelled(); });
            if (sink.cancelled()) return holos::EngineResult::cancelled;
        }
        std::vector<std::int16_t> pcm(2400, sample_value_);
        return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

struct HttpResponse {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpResponse http_request(std::uint16_t port, const std::string& raw_req) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) throw std::runtime_error("socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        throw std::runtime_error("connect");
    }
    std::size_t sent = 0;
    while (sent < raw_req.size()) {
        ssize_t n = ::send(fd, raw_req.data() + sent, raw_req.size() - sent, 0);
        if (n <= 0) { ::close(fd); throw std::runtime_error("send"); }
        sent += static_cast<std::size_t>(n);
    }
    std::string resp;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    auto sep = resp.find("\r\n\r\n");
    if (sep == std::string::npos) throw std::runtime_error("bad_http");
    HttpResponse out;
    out.headers = resp.substr(0, sep);
    out.body = resp.substr(sep + 4);
    auto sp = out.headers.find(' ');
    if (sp != std::string::npos) out.status = std::stoi(out.headers.substr(sp + 1, 3));
    return out;
}

std::string make_request(const std::string& method, const std::string& path,
                         const std::string& token, const std::string& body = "") {
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
    if (!token.empty()) req += "Authorization: Bearer " + token + "\r\n";
    if (!body.empty()) {
        req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n" + body;
    return req;
}

void require(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

using Json = nlohmann::json;

Json get_json(std::uint16_t port, const std::string& token, const std::string& path) {
    const auto response = http_request(port, make_request("GET", path, token));
    require(response.status == 200, "GET returned 200");
    return Json::parse(response.body);
}

void wait_ready(std::uint16_t port, const std::string& token, const std::string& path, const std::string& recipe) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        const auto status = get_json(port, token, path);
        require(status.at("recipe") == recipe, "Save status preserves submitted recipe");
        if (status.at("state") == "ready") return;
        require(status.at("state") == "queued" || status.at("state") == "rendering", "Save job still running");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);
    require(false, "Save job did not finish");
}

void check_pcm(const HttpResponse& response, bool wav, int marker) {
    require(response.status == 200, "audio returned 200");
    const auto chunk = response.body.find("\r\n");
    require(wav || chunk != std::string::npos, "live audio has chunk header");
    const auto offset = wav ? 44 : chunk + 2;
    require(response.body.size() >= offset + 2, "audio includes a PCM sample");
    const auto lo = static_cast<unsigned char>(response.body[offset]);
    const auto hi = static_cast<unsigned char>(response.body[offset + 1]);
    require((lo | (hi << 8)) == marker, "audio has expected generation and voice marker");
}

constexpr std::string_view alt_voice = "holos-uk-f2";

holos::AdaptiveEngines alternates(const std::string& recipe, int live_marker, int save_marker, int rate = 24000) {
    return {{std::make_shared<LifecycleEngine>(recipe, live_marker, nullptr, alt_voice, rate)},
            {std::make_shared<LifecycleEngine>(recipe, save_marker, nullptr, alt_voice, rate)}};
}

std::string voice_recipe(const Json& voices) {
    for (const auto& voice : voices) {
        if (voice.at("voice") == alt_voice) return voice.at("recipe").get<std::string>();
    }
    throw std::runtime_error("missing adaptive preset");
}

void check_adaptive(std::uint16_t port, const std::string& token, const Json& old_catalog,
                    const Json& new_catalog) {
    const auto old_live = voice_recipe(old_catalog.at("live"));
    const auto new_live = voice_recipe(new_catalog.at("live"));
    const auto old_saved = voice_recipe(old_catalog.at("offline"));
    const auto new_saved = voice_recipe(new_catalog.at("offline"));
    const auto old_recipe = old_catalog.at("offlineRecipe").get<std::string>();
    const auto new_recipe = new_catalog.at("offlineRecipe").get<std::string>();
    require(old_live == "alt-gen1" && new_live == "alt-gen2", "adaptive Play catalog cut over");
    require(old_saved != new_saved && old_recipe != new_recipe, "adaptive Save recipes changed together");

    auto play = [&](const std::string& recipe) {
        Json body{{"text", "Привіт"}, {"voice", alt_voice}, {"recipe", recipe},
                  {"textMode", holos::prepared_text_mode}, {"adaptiveVoiceVersion", 1}};
        return http_request(port, make_request("POST", "/v1/synthesize", token, body.dump()));
    };
    require(play(old_live).status == 412, "stale adaptive Play rejected");
    const auto fresh = play(new_live);
    require(fresh.headers.find("X-Holos-Recipe: " + new_live) != std::string::npos, "adaptive Play recipe header");
    check_pcm(fresh, false, 3333);

    const std::string path = "/v1/jobs/cccccccccccccccccccccccccccccccc";
    auto save = [&](const std::string& catalog_recipe, const std::string& segment_recipe) {
        Json segment{{"text", "Привіт"}, {"voice", alt_voice}, {"recipe", segment_recipe}};
        Json block{{"id", 1}, {"segments", Json::array({segment})}};
        Json chapter{{"id", 7}, {"blocks", Json::array({block})}};
        Json config{{"speed", 1.0}, {"recipe", catalog_recipe},
                    {"textMode", holos::prepared_text_mode}, {"adaptiveVoiceVersion", 1}};
        Json body{{"config", config}, {"chapters", Json::array({chapter})}};
        return http_request(port, make_request("PUT", path, token, body.dump()));
    };
    require(save(old_recipe, old_saved).status == 412, "stale adaptive Save catalog rejected");
    require(save(new_recipe, old_saved).status == 412, "stale adaptive Save segment rejected");
    const auto submitted = save(new_recipe, new_saved);
    require(submitted.status == 202 && Json::parse(submitted.body).at("recipe") == new_recipe,
            "fresh adaptive Save receipt matches capabilities");
    wait_ready(port, token, path, new_recipe);
    check_pcm(http_request(port, make_request("GET", path + "/chapters/7/chapter.wav", token)), true, 4444);
}

void reject_topology_change(holos::Gateway& gateway, const std::string& token, bool paired) {
    const auto port = gateway.port();
    const auto before = get_json(port, token, "/v1/diagnostics/models");
    const auto capabilities = get_json(port, token, "/v1/capabilities");
    bool rejected = false;
    try {
        gateway.stage_and_activate([&] {
            holos::ProfileGeneration candidate;
            candidate.live = std::make_shared<LifecycleEngine>("other-live", 7777);
            if (!paired) candidate.offline = std::make_shared<LifecycleEngine>("other-save", 8888);
            return candidate;
        });
    } catch (const holos::RuntimeError& error) {
        rejected = std::string_view(error.what()) == "incompatible_profile_generation";
    }
    require(rejected, "changing Save availability requires restart");
    const auto after = get_json(port, token, "/v1/diagnostics/models");
    require(after.at("generation") == before.at("generation") &&
            after.at("failedActivations") == before.at("failedActivations").get<int>() + 1,
            "incompatible activation counted without publication");
    require(capabilities == get_json(port, token, "/v1/capabilities"), "capabilities unchanged on rejection");
    require(after.at("liveRecipe") == capabilities.at("live").at("recipe"), "Play diagnostics match capabilities");
    require(after.at("offlineRecipe").is_null() == !paired && capabilities.at("offline").is_null() == !paired,
            "Save availability unchanged");
    if (paired) {
        require(after.at("offlineRecipe") == capabilities.at("offline").at("recipe"), "Save diagnostics match capabilities");
    } else {
        auto response = http_request(port, make_request("PUT", "/v1/jobs/dddddddddddddddddddddddddddddddd", token,
            R"({"config":{"recipe":"other-save","speed":1},"blocks":[{"id":1,"text":"Привіт"}]})"));
        require(response.status == 404, "live-only gateway still has no Save worker");
        check_pcm(http_request(port, make_request("POST", "/v1/synthesize", token, R"({"text":"Привіт"})")), false, 2222);
    }
}

} // namespace

int main() {
    const std::string token = "0123456789abcdef0123456789abcdef";
    Gate play_gate, save_gate;
    std::atomic<std::uint64_t> fake_rss{200ULL * 1024 * 1024};

    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    addons.profile_id = "holos-fp32";
    addons.warmed = true;
    addons.init_ms = 123.5;
    addons.warmup_ms = 45.2;
    addons.memory_budget_bytes = 512ULL * 1024 * 1024;
    addons.memory_reader = [&] {
        return holos::MemorySnapshot{fake_rss.load(std::memory_order_acquire),
                                     fake_rss.load(std::memory_order_acquire)};
    };

    auto gen1_live = std::make_shared<LifecycleEngine>("holos-fp32-gen1", 1111, &play_gate);
    auto gen1_off = std::make_shared<LifecycleEngine>("holos-fp32-gen1", 1111, &save_gate);
    auto adaptive = alternates("alt-gen1", 1122, 1133);
    addons.flash_live = std::make_shared<LifecycleEngine>("flash-gen1", 1144, nullptr, holos::voice_id, 48000);
    addons.flash_offline = std::make_shared<LifecycleEngine>("flash-gen1", 1155, nullptr, holos::voice_id, 48000);
    addons.flash_adaptive = alternates("flash-alt-gen1", 1166, 1177, 48000);
    const std::vector<std::weak_ptr<holos::Engine>> old_engines{
        gen1_live, gen1_off, adaptive.live.front(), adaptive.offline.front(),
        addons.flash_live, addons.flash_offline, addons.flash_adaptive.live.front(), addons.flash_adaptive.offline.front()
    };
    holos::Gateway gw("127.0.0.1", 0, token, std::move(gen1_live), std::move(gen1_off),
                      std::move(adaptive), std::move(addons));

    const auto port = gw.port();
    std::thread server([&] { gw.serve(); });

    // 1. Verify initial capabilities and /v1/diagnostics/models
    Json old_catalog;
    {
        auto caps = http_request(port, make_request("GET", "/v1/capabilities", token));
        require(caps.status == 200, "initial capabilities 200");
        auto j = nlohmann::json::parse(caps.body);
        require(j.at("live").at("recipe") == "holos-fp32-gen1", "initial live recipe gen1");
        require(j.at("offline").at("recipe") == "holos-fp32-gen1", "initial offline recipe gen1");
        old_catalog = j.at("adaptiveVoices");
        require(old_catalog.contains("audioAddons"), "initial FlashSR catalog available");

        auto diag = http_request(port, make_request("GET", "/v1/diagnostics/models", token));
        require(diag.status == 200, "initial diagnostics/models 200");
        auto dj = nlohmann::json::parse(diag.body);
        require(dj.at("generation") == 1, "initial generation 1");
        require(dj.at("profileId") == "holos-fp32", "initial profileId");
        require(dj.at("warmed") == true, "initial warmed true");
        require(dj.at("withinBudget") == true, "initial withinBudget true");
        require(dj.at("retiredPinnedGenerations") == 0, "initial retiredPinned 0");
        require(dj.at("failedActivations") == 0, "initial failedActivations 0");
    }

    // 2. Failed staged activation (invalid asset / checksum failure) leaves gen1 active & usable
    {
        bool threw = false;
        try {
            gw.stage_and_activate([]() -> holos::ProfileGeneration {
                throw holos::RuntimeError("model_asset_checksum_failed");
            });
        } catch (const holos::RuntimeError& e) {
            threw = (std::string_view(e.what()) == "model_asset_checksum_failed");
        }
        require(threw, "invalid staged activation throws");
        auto diag = gw.profile_diagnostics();
        require(diag.generation == 1, "generation still 1 after failed load");
        require(diag.failed_activations == 1, "failedActivations == 1");
    }

    // 3. Memory budget guard rejects staged activation when over budget
    {
        fake_rss.store(600ULL * 1024 * 1024, std::memory_order_release);
        bool threw = false;
        try {
            gw.stage_and_activate([]() -> holos::ProfileGeneration {
                holos::ProfileGeneration g;
                g.profile_id = "holos-int8";
                g.live = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
                g.offline = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
                return g;
            });
        } catch (const holos::RuntimeError& e) {
            threw = (std::string_view(e.what()) == "memory_budget_exceeded");
        }
        require(threw, "over-budget staged activation rejected");
        auto diag = gw.profile_diagnostics();
        require(diag.generation == 1, "generation still 1 after budget rejection");
        require(diag.failed_activations == 2, "failedActivations == 2");
        require(!diag.within_budget, "diagnostics reports over budget");
        fake_rss.store(220ULL * 1024 * 1024, std::memory_order_release);
        threw = false;
        try {
            gw.stage_and_activate([] {
                holos::ProfileGeneration candidate;
                candidate.live = std::make_shared<LifecycleEngine>("large-live", 9999);
                candidate.offline = std::make_shared<LifecycleEngine>("large-save", 9999);
                candidate.estimated_bytes = UINT64_MAX;
                return candidate;
            });
        } catch (const holos::RuntimeError& e) {
            threw = std::string_view(e.what()) == "memory_budget_exceeded";
        }
        require(threw && gw.profile_diagnostics().generation == 1, "candidate estimate cannot wrap around budget");
    }

    // Catalog validation is part of staging, not a second commit after activation.
    {
        bool rejected = false;
        try {
            gw.stage_and_activate([] {
                holos::ProfileGeneration candidate;
                candidate.live = std::make_shared<LifecycleEngine>("bad-live", 9999);
                candidate.offline = std::make_shared<LifecycleEngine>("bad-save", 9999);
                candidate.adaptive.live.push_back(candidate.live);
                return candidate;
            });
        } catch (const holos::RuntimeError& error) {
            rejected = std::string_view(error.what()) == "invalid_profile_catalog";
        }
        require(rejected && gw.profile_diagnostics().generation == 1, "duplicate voice did not publish");
        require(get_json(port, token, "/v1/capabilities").at("adaptiveVoices") == old_catalog,
                "invalid catalog left previous generation intact");
    }

    // 4. Start in-flight Play and Save on gen1, then stage & activate gen2 mid-flight
    HttpResponse inflight_play_resp;
    std::thread play_thread([&] {
        inflight_play_resp = http_request(
            port, make_request("POST", "/v1/synthesize", token, R"({"text":"Привіт","speed":1.0})"));
    });
    const std::string gen1_job_id = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const auto gen1_request = make_request("PUT", "/v1/jobs/" + gen1_job_id, token,
        R"({"config":{"recipe":"holos-fp32-gen1","speed":1.0},"blocks":[{"id":1,"text":"Привіт"}]})");
    auto save_submit = http_request(port, gen1_request);
    require(save_submit.status == 202, "gen1 save accepted 202");

    // Wait until BOTH gen1 Play and gen1 Save are actively inside synthesize()
    {
        std::unique_lock l1(play_gate.mu);
        require(play_gate.cv.wait_for(l1, std::chrono::seconds(5), [&] { return play_gate.entered; }), "Play entered");
    }
    {
        std::unique_lock l2(save_gate.mu);
        require(save_gate.cv.wait_for(l2, std::chrono::seconds(5), [&] { return save_gate.entered; }), "Save entered");
    }

    // Activate gen2 while gen1 Play & Save are mid-flight
    auto live2 = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
    auto gen2 = gw.stage_and_activate([&]() -> holos::ProfileGeneration {
        holos::ProfileGeneration g;
        g.profile_id = "holos-int8";
        g.live = live2;
        g.offline = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
        g.adaptive = alternates("alt-gen2", 3333, 4444);
        g.warmed = true;
        g.init_ms = 88.0;
        g.warmup_ms = 21.0;
        return g;
    });
    require(gen2->generation == 2, "gen2 activated");
    require(gw.retire_under_pressure() == 1, "gen1 still pinned while Play/Save in flight");

    // Verify capabilities & diagnostics immediately reflect gen2
    Json new_catalog;
    {
        auto caps = http_request(port, make_request("GET", "/v1/capabilities", token));
        auto j = nlohmann::json::parse(caps.body);
        require(j.at("live").at("recipe") == "holos-int8-gen2", "capabilities live immediately gen2");
        require(j.at("offline").at("recipe") == "holos-int8-gen2", "capabilities offline immediately gen2");
        new_catalog = j.at("adaptiveVoices");
        require(!j.contains("audioAddons") && !new_catalog.contains("audioAddons"),
                "omitted FlashSR profiles do not survive activation");

        auto diag = http_request(port, make_request("GET", "/v1/diagnostics/models", token));
        auto dj = nlohmann::json::parse(diag.body);
        require(dj.at("generation") == 2, "diagnostics generation 2");
        require(dj.at("retiredPinnedGenerations") == 1, "diagnostics retiredPinned == 1");
    }

    // Release gen1 barriers and verify both in-flight Play and Save complete with gen1
    {
        std::lock_guard l1(play_gate.mu);
        play_gate.release = true;
    }
    play_gate.cv.notify_all();
    {
        std::lock_guard l2(save_gate.mu);
        save_gate.release = true;
    }
    save_gate.cv.notify_all();

    play_thread.join();
    check_pcm(inflight_play_resp, false, 1111);
    require(inflight_play_resp.headers.find("X-Holos-Recipe: holos-fp32-gen1") != std::string::npos,
            "in-flight gen1 play kept gen1 recipe header");

    // Completed jobs keep their receipt and downloads, not the archived model sessions.
    wait_ready(port, token, "/v1/jobs/" + gen1_job_id, "holos-fp32-gen1");
    require(gw.retire_under_pressure() == 0, "finished jobs release their generation before deletion");
    for (const auto& engine : old_engines) require(engine.expired(), "old engine expired while job still downloadable");
    const auto retry = http_request(port, gen1_request);
    require(retry.status == 202 && retry.body == save_submit.body, "exact retry preserves old receipt after activation");
    auto ready_doc = http_request(port, make_request("GET", "/v1/jobs/" + gen1_job_id + "/chapter.wav.ready", token));
    require(ready_doc.status == 200, "gen1 ready artifact 200");
    require(ready_doc.body.find("version=2\n") != std::string::npos, "gen1 chapter.wav.ready v2 valid");
    auto wav_doc = http_request(port, make_request("GET", "/v1/jobs/" + gen1_job_id + "/chapter.wav", token));
    require(wav_doc.status == 200 && wav_doc.body.size() >= 44 + 4800, "gen1 chapter.wav 200");
    check_pcm(wav_doc, true, 1111);
    reject_topology_change(gw, token, true);
    check_adaptive(port, token, old_catalog, new_catalog);

    // Verify new Play and Save after swap use gen2, and test S163 single-voice recipe precondition
    {
        auto caps_after = http_request(port, make_request("GET", "/v1/capabilities", token));
        require(caps_after.status == 200, "post-swap capabilities 200");
        const auto cap_j = Json::parse(caps_after.body);
        require(cap_j.at("live").value("recipePrecondition", false),
                "S163 capabilities advertises live.recipePrecondition=true");

        const int before_stale = live2->calls.load();
        auto stale_play = http_request(
            port, make_request("POST", "/v1/synthesize", token,
                               R"({"text":"Привіт","speed":1.0,"recipe":"holos-fp32-gen1"})"));
        require(stale_play.status == 412 && Json::parse(stale_play.body).at("error") == "recipe_changed",
                "S163 stale single-voice recipe returns 412 recipe_changed");
        require(live2->calls.load() == before_stale,
                "S163 stale single-voice recipe executes 0 engine invocations");

        for (const std::string& bad_body : {
                 std::string(R"({"text":"Привіт","speed":1.0,"recipe":123})"),
                 std::string(R"({"text":"Привіт","speed":1.0,"recipe":""})"),
                 std::string(R"({"text":"Привіт","speed":1.0,"recipe":"bad recipe"})"),
                 std::string(R"({"text":"Привіт","speed":1.0,"recipe":")") + std::string(129, 'a') + "\"}"
             }) {
            auto bad_play = http_request(port, make_request("POST", "/v1/synthesize", token, bad_body));
            require(bad_play.status == 400 &&
                        Json::parse(bad_play.body).at("error") == "invalid_synthesis_request",
                    "S163 malformed single-voice recipe returns 400");
        }
        require(live2->calls.load() == before_stale,
                "S163 malformed single-voice recipes execute 0 engine invocations");

        auto matched_play = http_request(
            port, make_request("POST", "/v1/synthesize", token,
                               R"({"text":"Привіт","speed":1.0,"recipe":"holos-int8-gen2"})"));
        check_pcm(matched_play, false, 2222);
        require(matched_play.headers.find("X-Holos-Recipe: holos-int8-gen2") != std::string::npos,
                "S163 matching single-voice recipe succeeds");
        require(live2->calls.load() == before_stale + 1,
                "S163 matching single-voice recipe invokes active engine once");
    }

    auto gen2_play = http_request(
        port, make_request("POST", "/v1/synthesize", token, R"({"text":"Привіт","speed":1.0})"));
    check_pcm(gen2_play, false, 2222);
    require(gen2_play.headers.find("X-Holos-Recipe: holos-int8-gen2") != std::string::npos,
            "gen2 play uses gen2 recipe");

    const std::string gen2_job_id = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    auto stale = http_request(port, make_request("PUT", "/v1/jobs/" + gen2_job_id, token,
        R"({"config":{"recipe":"holos-fp32-gen1","speed":1.0},"blocks":[{"id":1,"text":"Привіт"}]})"));
    require(stale.status == 412, "fresh key cannot select prior Save worker");
    auto gen2_save = http_request(
        port, make_request("PUT", "/v1/jobs/" + gen2_job_id, token,
                           R"({"config":{"recipe":"holos-int8-gen2","speed":1.0},"blocks":[{"id":1,"text":"Привіт"}]})"));
    require(gen2_save.status == 202 && Json::parse(gen2_save.body).at("recipe") == "holos-int8-gen2",
            "gen2 Save receipt agrees with active generation");
    wait_ready(port, token, "/v1/jobs/" + gen2_job_id, "holos-int8-gen2");
    check_pcm(http_request(port, make_request("GET", "/v1/jobs/" + gen2_job_id + "/chapter.wav", token)), true, 2222);

    auto del = http_request(port, make_request("DELETE", "/v1/jobs/" + gen1_job_id, token));
    require(del.status == 202, "delete gen1 job 202");
    require(gw.profile_diagnostics().retired_pinned_generations == 0, "diagnostics retiredPinned == 0");
    gw.stop();
    server.join();

    // Restart with a live-only gateway; enabling Save also requires a restart.
    {
        holos::AudioAddonEngines restart_addons;
        restart_addons.timing_diagnostics = true;
        restart_addons.profile_id = "holos-int8";
        restart_addons.warmed = false;
        auto r_live = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
        holos::Gateway gw2("127.0.0.1", 0, token, r_live, {}, {}, std::move(restart_addons));
        std::thread s2([&] { gw2.serve(); });
        auto diag2 = http_request(gw2.port(), make_request("GET", "/v1/diagnostics/models", token));
        require(diag2.status == 200, "restarted diagnostics/models 200");
        auto dj2 = nlohmann::json::parse(diag2.body);
        require(dj2.at("generation") == 1, "restarted generation resets to 1");
        require(dj2.at("profileId") == "holos-int8", "restarted profileId");
        require(dj2.at("warmed") == false, "restarted warmed false");
        reject_topology_change(gw2, token, false);
        gw2.stop();
        s2.join();
    }

    // S163: uppercase Supertonic preset recipe precondition works and mismatch returns 412 with 0 calls.
    {
        auto st_live = std::make_shared<LifecycleEngine>("supertonic-3-F1-uk-5step-r2", 3333, nullptr, "supertonic-3-F1", 44100);
        holos::Gateway gw3("127.0.0.1", 0, token, st_live);
        std::thread s3([&] { gw3.serve(); });
        auto ok = http_request(
            gw3.port(), make_request("POST", "/v1/synthesize", token,
                                     R"({"text":"Привіт","voice":"supertonic-3-F1","recipe":"supertonic-3-F1-uk-5step-r2"})"));
        check_pcm(ok, false, 3333);
        require(ok.headers.find("X-Holos-Recipe: supertonic-3-F1-uk-5step-r2") != std::string::npos,
                "S163 uppercase Supertonic recipe precondition accepted");
        require(st_live->calls.load() == 1, "S163 uppercase Supertonic invoked once");
        auto mismatch = http_request(
            gw3.port(), make_request("POST", "/v1/synthesize", token,
                                     R"({"text":"Привіт","voice":"supertonic-3-F1","recipe":"supertonic-3-F2-uk-5step-r2"})"));
        require(mismatch.status == 412 && Json::parse(mismatch.body).at("error") == "recipe_changed",
                "S163 uppercase Supertonic mismatch returns 412 recipe_changed");
        require(st_live->calls.load() == 1, "S163 uppercase Supertonic mismatch executes 0 calls");
        gw3.stop();
        s3.join();
    }

    std::cout << "profile_lifecycle_contract: ALL PASSED\n";
    return 0;
}
