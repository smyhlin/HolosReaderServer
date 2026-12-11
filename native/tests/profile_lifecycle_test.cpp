#include "holos/gateway.hpp"
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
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
    std::shared_ptr<std::atomic<int>> destroyed_counter_;
public:
    LifecycleEngine(std::string recipe, std::int16_t sample_value,
                    Gate* gate = nullptr,
                    std::shared_ptr<std::atomic<int>> destroyed_counter = nullptr)
        : recipe_(std::move(recipe)), sample_value_(sample_value),
          gate_(gate), destroyed_counter_(std::move(destroyed_counter)) {}
    ~LifecycleEngine() override {
        if (destroyed_counter_) destroyed_counter_->fetch_add(1, std::memory_order_acq_rel);
    }
    std::string_view recipe() const noexcept override { return recipe_; }
    std::string_view backend() const noexcept override { return "test-lifecycle"; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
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

} // namespace

int main() {
    const std::string token = "0123456789abcdef0123456789abcdef";
    Gate play_gate, save_gate;
    auto gen1_destroyed = std::make_shared<std::atomic<int>>(0);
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

    auto gen1_live = std::make_shared<LifecycleEngine>("holos-fp32-gen1", 1111, &play_gate, gen1_destroyed);
    auto gen1_off = std::make_shared<LifecycleEngine>("holos-fp32-gen1", 1111, &save_gate, gen1_destroyed);

    holos::Gateway gw("127.0.0.1", 0, token, gen1_live, gen1_off, {}, std::move(addons));
    // Release local handles so only Gateway / ProfileRegistry / Jobs hold gen1 engines.
    gen1_live.reset();
    gen1_off.reset();

    const auto port = gw.port();
    std::thread server([&] { gw.serve(); });

    // 1. Verify initial capabilities and /v1/diagnostics/models
    {
        auto caps = http_request(port, make_request("GET", "/v1/capabilities", token));
        require(caps.status == 200, "initial capabilities 200");
        auto j = nlohmann::json::parse(caps.body);
        require(j.at("live").at("recipe") == "holos-fp32-gen1", "initial live recipe gen1");
        require(j.at("offline").at("recipe") == "holos-fp32-gen1", "initial offline recipe gen1");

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
    }

    // 4. Start in-flight Play and Save on gen1, then stage & activate gen2 mid-flight
    HttpResponse inflight_play_resp;
    std::thread play_thread([&] {
        inflight_play_resp = http_request(
            port, make_request("POST", "/v1/synthesize", token, R"({"text":"Привіт","speed":1.0})"));
    });
    const std::string gen1_job_id = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    auto save_submit = http_request(
        port, make_request("PUT", "/v1/jobs/" + gen1_job_id, token,
                           R"({"config":{"recipe":"holos-fp32-gen1","speed":1.0},"blocks":[{"id":1,"text":"Привіт"}]})"));
    require(save_submit.status == 202, "gen1 save accepted 202");

    // Wait until BOTH gen1 Play and gen1 Save are actively inside synthesize()
    {
        std::unique_lock l1(play_gate.mu);
        play_gate.cv.wait(l1, [&] { return play_gate.entered; });
    }
    {
        std::unique_lock l2(save_gate.mu);
        save_gate.cv.wait(l2, [&] { return save_gate.entered; });
    }

    // Activate gen2 while gen1 Play & Save are mid-flight
    auto gen2 = gw.stage_and_activate([]() -> holos::ProfileGeneration {
        holos::ProfileGeneration g;
        g.profile_id = "holos-int8";
        g.live = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
        g.offline = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
        g.warmed = true;
        g.init_ms = 88.0;
        g.warmup_ms = 21.0;
        return g;
    });
    require(gen2->generation == 2, "gen2 activated");
    require(gw.retire_under_pressure() == 1, "gen1 still pinned while Play/Save in flight");

    // Verify capabilities & diagnostics immediately reflect gen2
    {
        auto caps = http_request(port, make_request("GET", "/v1/capabilities", token));
        auto j = nlohmann::json::parse(caps.body);
        require(j.at("live").at("recipe") == "holos-int8-gen2", "capabilities live immediately gen2");
        require(j.at("offline").at("recipe") == "holos-int8-gen2", "capabilities offline immediately gen2");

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
    require(inflight_play_resp.status == 200, "in-flight gen1 play 200");
    require(inflight_play_resp.headers.find("X-Holos-Recipe: holos-fp32-gen1") != std::string::npos,
            "in-flight gen1 play kept gen1 recipe header");

    // Poll gen1 save job until ready, verify receipt matches gen1
    for (int i = 0; i < 100; ++i) {
        auto st = http_request(port, make_request("GET", "/v1/jobs/" + gen1_job_id, token));
        auto sj = nlohmann::json::parse(st.body);
        if (sj.at("state") == "ready") {
            require(sj.at("recipe") == "holos-fp32-gen1", "in-flight gen1 save status recipe == gen1");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    auto ready_doc = http_request(port, make_request("GET", "/v1/jobs/" + gen1_job_id + "/chapter.wav.ready", token));
    require(ready_doc.status == 200, "gen1 ready artifact 200");
    require(ready_doc.body.find("version=2\n") != std::string::npos, "gen1 chapter.wav.ready v2 valid");
    auto wav_doc = http_request(port, make_request("GET", "/v1/jobs/" + gen1_job_id + "/chapter.wav", token));
    require(wav_doc.status == 200 && wav_doc.body.size() >= 44 + 4800, "gen1 chapter.wav 200");
    std::int16_t first_sample = 0;
    std::memcpy(&first_sample, wav_doc.body.data() + 44, sizeof(first_sample));
    require(first_sample == 1111, "gen1 chapter.wav rendered by gen1 engine");

    // Verify new Play and Save after swap use gen2
    auto gen2_play = http_request(
        port, make_request("POST", "/v1/synthesize", token, R"({"text":"Привіт","speed":1.0})"));
    require(gen2_play.status == 200, "gen2 play 200");
    require(gen2_play.headers.find("X-Holos-Recipe: holos-int8-gen2") != std::string::npos,
            "gen2 play uses gen2 recipe");

    const std::string gen2_job_id = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    auto gen2_save = http_request(
        port, make_request("PUT", "/v1/jobs/" + gen2_job_id, token,
                           R"({"config":{"recipe":"holos-int8-gen2","speed":1.0},"blocks":[{"id":1,"text":"Привіт"}]})"));
    require(gen2_save.status == 202, "gen2 save accepted 202");
    for (int i = 0; i < 100; ++i) {
        auto st = http_request(port, make_request("GET", "/v1/jobs/" + gen2_job_id, token));
        auto sj = nlohmann::json::parse(st.body);
        if (sj.at("state") == "ready") {
            require(sj.at("recipe") == "holos-int8-gen2", "gen2 save status recipe == gen2");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // 5. Safe retirement under pressure: delete gen1 job and verify gen1 pin drops cleanly
    auto del = http_request(port, make_request("DELETE", "/v1/jobs/" + gen1_job_id, token));
    require(del.status == 202, "delete gen1 job 202");
    require(gw.retire_under_pressure() == 0, "retiredPinnedGenerations drops to 0 after gen1 work finishes");
    require(gw.profile_diagnostics().retired_pinned_generations == 0, "diagnostics retiredPinned == 0");
    require(gen1_destroyed->load(std::memory_order_acquire) == 2, "gen1 live & offline engines actually destroyed on retirement");

    // Stop gateway and verify gen1 engines are destroyed cleanly (GatewayState holds initial engine ref until teardown)
    gw.stop();
    server.join();

    // 6. Restart cleanly with gen2
    {
        holos::AudioAddonEngines restart_addons;
        restart_addons.timing_diagnostics = true;
        restart_addons.profile_id = "holos-int8";
        restart_addons.warmed = false;
        auto r_live = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
        auto r_off = std::make_shared<LifecycleEngine>("holos-int8-gen2", 2222);
        holos::Gateway gw2("127.0.0.1", 0, token, r_live, r_off, {}, std::move(restart_addons));
        std::thread s2([&] { gw2.serve(); });
        auto diag2 = http_request(gw2.port(), make_request("GET", "/v1/diagnostics/models", token));
        require(diag2.status == 200, "restarted diagnostics/models 200");
        auto dj2 = nlohmann::json::parse(diag2.body);
        require(dj2.at("generation") == 1, "restarted generation resets to 1");
        require(dj2.at("profileId") == "holos-int8", "restarted profileId");
        require(dj2.at("warmed") == false, "restarted warmed false");
        gw2.stop();
        s2.join();
    }

    std::cout << "profile_lifecycle_contract: ALL PASSED\n";
    return 0;
}
