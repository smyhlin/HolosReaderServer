#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>

namespace holos {

struct TimingEvent {
    std::string_view operation; // "play" or "save"
    bool queued = false;        // false for unqueued Play, true for queued Save
    std::string_view outcome;   // "completed", "cancelled", "failed", "no_speech", "rejected_busy", "rejected_queue_full"
    double queue_wait_ms = 0.0;
    std::optional<double> server_first_pcm_ms; // server PCM callback, distinct from phone audio start
    double synthesis_ms = 0.0;
    double total_ms = 0.0;
    std::uint64_t pcm_frames = 0;
    int sample_rate = 0;
};

class TimingDiagnostics {
public:
    static constexpr std::size_t max_events = 64;

    void record(TimingEvent event) {
        std::lock_guard lock(mutex_);
        if (events_.size() >= max_events) events_.pop_front();
        events_.push_back(std::move(event));
    }

    nlohmann::json snapshot(int active_play_slots, std::size_t save_queue_depth) const {
        std::lock_guard lock(mutex_);
        nlohmann::json list = nlohmann::json::array();
        for (const auto& e : events_) {
            nlohmann::json item{
                {"operation", e.operation},
                {"queued", e.queued},
                {"outcome", e.outcome},
                {"queueWaitMs", e.queue_wait_ms},
                {"serverFirstPcmMs", e.server_first_pcm_ms ? nlohmann::json(*e.server_first_pcm_ms) : nlohmann::json(nullptr)},
                {"synthesisMs", e.synthesis_ms},
                {"totalMs", e.total_ms},
                {"pcmFrames", e.pcm_frames},
                {"sampleRate", e.sample_rate},
            };
            list.push_back(std::move(item));
        }
        return nlohmann::json{
            {"version", 1},
            {"clock", "monotonic_steady_ms"},
            {"firstPcmScope", "server_pcm_callback"},
            {"activePlaySlots", active_play_slots},
            {"saveQueueDepth", save_queue_depth},
            {"events", std::move(list)},
        };
    }

private:
    mutable std::mutex mutex_;
    std::deque<TimingEvent> events_;
};

inline double duration_ms(std::chrono::steady_clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

} // namespace holos
