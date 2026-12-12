#include "holos/gateway.hpp"
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <chrono>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Clock : std::chrono::steady_clock {
    static inline time_point current{};
    static time_point now() { return current; }
};

struct Worker final : holos::Engine {
    explicit Worker(Clock::duration cost) : cost(cost) {}
    Clock::duration cost;
    int calls = 0;
    std::string_view backend() const noexcept override { return "fixture"; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        ++calls;
        Clock::current += cost;
        const std::int16_t pcm[] = {1024, -1024};
        return sink.send(pcm) ? holos::EngineResult::completed : holos::EngineResult::failed;
    }
    void probe() {
        holos::PcmSink sink([] { return false; }, [](auto pcm) { return !pcm.empty(); });
        require(synthesize("synthetic probe", 1, sink) == holos::EngineResult::completed, "probe failed");
    }
};

constexpr char token[] = "0123456789abcdef0123456789abcdef";
std::string get(std::uint16_t port, bool authenticated) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    require(fd >= 0, "socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect");
    std::string request = "GET /v1/diagnostics/models HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
    if (authenticated) request += std::string("Authorization: Bearer ") + token + "\r\n";
    request += "\r\n";
    for (std::size_t sent = 0; sent < request.size();) {
        const auto n = send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
        require(n > 0, "send");
        sent += n;
    }
    std::string response;
    char buf[2048];
    for (;;) {
        const auto n = recv(fd, buf, sizeof(buf), 0);
        require(n >= 0, "recv");
        if (!n) break;
        response.append(buf, n);
    }
    close(fd);
    return response;
}
}

int main() {
    auto live = std::make_shared<Worker>(2ms);
    auto save = std::make_shared<Worker>(7ms);
    Worker alternate(3ms), flash(11ms), flash_save(13ms);
    holos::AudioAddonEngines addons;
    addons.timing_diagnostics = true;
    holos::ModelStartup<Clock> startup(true);
    auto& c = startup.coverage;
    Clock::current += 5ms;
    startup.preset(c.live, true, [&] { live->probe(); });
    startup.preset(c.live, true, [&] { alternate.probe(); });
    startup.preset(c.live, false, [&] { alternate.probe(); });
    startup.publish(addons);
    require(addons.warmed && addons.warmup_ms == 5 && alternate.calls == 1, "shared presets");
    Clock::current += 17ms;
    startup.preset(c.offline, false, [&] { save->probe(); });
    startup.preset(c.flash_live, true, [&] { flash.probe(); });
    startup.preset(c.flash_offline, true, [&] { flash_save.probe(); });
    startup.publish(addons);
    require(!addons.warmed && save->calls == 0, "FlashSR incorrectly warmed plain Save");
    require(live->calls == 1 && flash.calls == 1 && flash_save.calls == 1, "independent probes");
    holos::Gateway gateway("127.0.0.1", 0, token, live, save, {}, addons);
    std::jthread server([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { gateway.stop(); });
        gateway.serve();
    });
    const auto denied = get(gateway.port(), false);
    require(denied.starts_with("HTTP/1.1 401") && denied.find("warmupMs") == std::string::npos, "private diagnostic");
    const auto response = get(gateway.port(), true);
    require(response.starts_with("HTTP/1.1 200") && response.size() < 4096 &&
            response.find("synthetic probe") == std::string::npos && response.find(token) == std::string::npos,
            "bounded private metadata");
    const auto doc = nlohmann::json::parse(response.substr(response.find("\r\n\r\n") + 4));
    const auto& info = doc.at("warmup");
    require(doc.at("warmed") == false && doc.at("warmupMs") == 29 && doc.at("initMs") == 22, "totals");
    require(info.at("live").at("presets") == 3 && info.at("live").at("probes") == 2 &&
            info.at("live").at("warmupMs") == 5, "live coverage");
    require(info.at("offline").at("warmed") == false && info.at("offline").at("warmupMs") == 0 &&
            info.at("mixedLive").is_null(), "cold versus absent");
    require(info.at("flashLive").at("warmupMs") == 11 && info.at("flashOffline").at("warmupMs") == 13,
            "FlashSR split");

    holos::ModelStartup<Clock> mixed(true);
    mixed.preset(mixed.coverage.live, true, [&] { live->probe(); });
    mixed.preset(mixed.coverage.offline, true, [&] { save->probe(); });
    mixed.publish(addons);
    require(addons.warmed && addons.warmup_ms == 9 && save->calls == 1, "probed Save");
    mixed.coverage.mixed_live.presets = 10;
    mixed.publish(addons);
    require(!addons.warmed && addons.warmup.mixed_live.probes == 0, "cold mixed runtime");

    holos::ModelStartup<Clock> disabled(false);
    disabled.preset(disabled.coverage.live, true, [&] { live->probe(); });
    disabled.preset(disabled.coverage.flash_offline, true, [&] { flash_save.probe(); });
    disabled.publish(addons);
    require(!addons.warmed && !addons.warmup_ms && live->calls == 2 && flash_save.calls == 1,
            "disabled warmup ran probes");
}
