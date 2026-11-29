#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>

namespace holos {

enum class TimingOperation { play, save };

enum class TimingOutcome {
    completed,
    cancelled,
    failed,
    no_speech,
    rejected_busy,
    rejected_queue_full,
};

constexpr std::string_view to_string(TimingOperation op) noexcept {
    switch (op) {
        case TimingOperation::play: return "play";
        case TimingOperation::save: return "save";
    }
    return "unknown";
}

constexpr std::string_view to_string(TimingOutcome outcome) noexcept {
    switch (outcome) {
        case TimingOutcome::completed: return "completed";
        case TimingOutcome::cancelled: return "cancelled";
        case TimingOutcome::failed: return "failed";
        case TimingOutcome::no_speech: return "no_speech";
        case TimingOutcome::rejected_busy: return "rejected_busy";
        case TimingOutcome::rejected_queue_full: return "rejected_queue_full";
    }
    return "unknown";
}

/**
 * Sanitized, lifetime-independent monotonic timing record.
 *
 * Timing boundaries (std::chrono::steady_clock):
 * - queue_wait_ms: monotonic ms spent queued before synthesis starts (0.0 for unqueued Play).
 * - server_first_pcm_ms: monotonic ms from request acceptance / job creation to the first
 *   non-empty server PCM callback (includes queue_wait_ms for queued Save; nullopt if no PCM).
 * - synthesis_ms: monotonic ms spent in synthesis (Play: engine synthesis call; Save: worker
 *   dequeue through block synthesis, WAV/index writes, and chapter publication).
 * - total_ms: monotonic ms from request acceptance / job creation to terminal completion.
 */
struct TimingEvent {
    TimingOperation operation = TimingOperation::play;
    bool queued = false; // false for unqueued Play, true for queued Save
    TimingOutcome outcome = TimingOutcome::failed;
    double queue_wait_ms = 0.0;
    std::optional<double> server_first_pcm_ms;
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
        events_.push_back(event);
    }

    nlohmann::json snapshot(int active_play_slots, std::size_t save_queue_depth) const {
        std::lock_guard lock(mutex_);
        nlohmann::json list = nlohmann::json::array();
        for (const auto& e : events_) {
            nlohmann::json item{
                {"operation", to_string(e.operation)},
                {"queued", e.queued},
                {"outcome", to_string(e.outcome)},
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
            {"firstPcmScope", "server_pcm_callback_since_accept"},
            {"synthesisScope", "play_engine_call_or_save_render_and_publish"},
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
