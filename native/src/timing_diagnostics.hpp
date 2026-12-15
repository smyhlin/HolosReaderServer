#pragma once

#include <atomic>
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
    delivery_failed,
    no_speech,
    rejected_busy,
    rejected_queue_full,
};

enum class TimingSynthesisStatus {
    succeeded,
    failed,
    cancelled,
    no_speech,
    not_started,
};

enum class TimingDeliveryStatus {
    succeeded,
    failed,
    not_started,
};

enum class SaveStorageStage { spool, staging, writing, publication, receipt };

constexpr std::string_view to_string(SaveStorageStage stage) noexcept {
    switch (stage) {
        case SaveStorageStage::spool: return "spool";
        case SaveStorageStage::staging: return "staging";
        case SaveStorageStage::writing: return "writing";
        case SaveStorageStage::publication: return "publication";
        case SaveStorageStage::receipt: return "receipt";
    }
    return "unknown";
}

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
        case TimingOutcome::delivery_failed: return "delivery_failed";
        case TimingOutcome::no_speech: return "no_speech";
        case TimingOutcome::rejected_busy: return "rejected_busy";
        case TimingOutcome::rejected_queue_full: return "rejected_queue_full";
    }
    return "unknown";
}

constexpr std::string_view to_string(TimingSynthesisStatus status) noexcept {
    switch (status) {
        case TimingSynthesisStatus::succeeded: return "succeeded";
        case TimingSynthesisStatus::failed: return "failed";
        case TimingSynthesisStatus::cancelled: return "cancelled";
        case TimingSynthesisStatus::no_speech: return "no_speech";
        case TimingSynthesisStatus::not_started: return "not_started";
    }
    return "unknown";
}

constexpr std::string_view to_string(TimingDeliveryStatus status) noexcept {
    switch (status) {
        case TimingDeliveryStatus::succeeded: return "succeeded";
        case TimingDeliveryStatus::failed: return "failed";
        case TimingDeliveryStatus::not_started: return "not_started";
    }
    return "unknown";
}

/**
 * Bounded, strictly boolean add-on stage indicators (zero private voice names,
 * book text, credentials, or unbounded labels).
 */
struct TimingAddonStages {
    bool prepared_text = false;
    bool adaptive_voice = false;
    bool flashsr = false;
    bool ogg_opus = false;
    bool emotion_pacing = false;
};

/**
 * Sanitized point-in-time slot, queue, and spool capacity snapshot (zero filesystem paths).
 */
struct TimingRuntimeState {
    int active_play_slots = 0;
    int max_play_slots = 1;
    std::size_t active_download_slots = 0;
    std::size_t max_download_slots = 2;
    std::size_t save_queue_depth = 0;
    std::size_t rendering_save_jobs = 0;
    std::size_t active_save_jobs = 0;
    std::size_t max_save_jobs = 4;
    bool spool_enabled = false;
    bool spool_writable = false;
    // Logical bytes of published receipts for retained chapters, including optional
    // timing; excludes in-progress files and filesystem allocation overhead.
    std::uint64_t spooled_bytes = 0;
    std::optional<std::uint64_t> spool_free_bytes;
    std::optional<std::uint64_t> spool_capacity_bytes;
};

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
    TimingSynthesisStatus synthesis_status = TimingSynthesisStatus::not_started;
    TimingDeliveryStatus delivery_status = TimingDeliveryStatus::not_started;
    double queue_wait_ms = 0.0;
    std::optional<double> server_first_pcm_ms;
    double synthesis_ms = 0.0;
    double total_ms = 0.0;
    std::uint64_t pcm_frames = 0;
    int sample_rate = 0;
    TimingAddonStages addons{};
    std::optional<SaveStorageStage> storage_failure;
};

inline double generated_audio_ms(std::uint64_t pcm_frames, int sample_rate) noexcept {
    if (sample_rate <= 0 || pcm_frames == 0) return 0.0;
    return static_cast<double>(pcm_frames) * 1000.0 / static_cast<double>(sample_rate);
}

class TimingDiagnostics {
public:
    static constexpr std::size_t max_events = 64;

    void record(TimingEvent event) {
        const double audio_ms = generated_audio_ms(event.pcm_frames, event.sample_rate);
        std::lock_guard lock(mutex_);
        ++recorded_events_;
        if (events_.size() >= max_events) {
            events_.pop_front();
            ++evicted_events_;
        }
        auto& op_counts = event.operation == TimingOperation::play ? play_counts_ : save_counts_;
        ++op_counts.total;
        switch (event.outcome) {
            case TimingOutcome::completed: ++op_counts.completed; break;
            case TimingOutcome::cancelled: ++op_counts.cancelled; break;
            case TimingOutcome::failed: ++op_counts.failed; break;
            case TimingOutcome::delivery_failed: ++op_counts.delivery_failed; break;
            case TimingOutcome::no_speech: ++op_counts.no_speech; break;
            case TimingOutcome::rejected_busy: ++op_counts.rejected_busy; break;
            case TimingOutcome::rejected_queue_full: ++op_counts.rejected_queue_full; break;
        }
        total_pcm_frames_ += event.pcm_frames;
        total_generated_audio_ms_ += audio_ms;
        total_synthesis_ms_ += event.synthesis_ms;
        if (event.addons.prepared_text) ++addon_counts_.prepared_text;
        if (event.addons.adaptive_voice) ++addon_counts_.adaptive_voice;
        if (event.addons.flashsr) ++addon_counts_.flashsr;
        if (event.addons.ogg_opus) ++addon_counts_.ogg_opus;
        if (event.addons.emotion_pacing) ++addon_counts_.emotion_pacing;
        events_.push_back(event);
    }

    void record_download_rejected() noexcept {
        downloads_busy_rejected_.fetch_add(1, std::memory_order_relaxed);
    }

    void record_spool_unavailable() noexcept {
        spool_unavailable_errors_.fetch_add(1, std::memory_order_relaxed);
    }

    nlohmann::json snapshot(const TimingRuntimeState& state) const {
        std::lock_guard lock(mutex_);
        nlohmann::json list = nlohmann::json::array();
        for (const auto& e : events_) {
            nlohmann::json item{
                {"operation", to_string(e.operation)},
                {"queued", e.queued},
                {"outcome", to_string(e.outcome)},
                {"synthesisStatus", to_string(e.synthesis_status)},
                {"deliveryStatus", to_string(e.delivery_status)},
                {"queueWaitMs", e.queue_wait_ms},
                {"serverFirstPcmMs", e.server_first_pcm_ms ? nlohmann::json(*e.server_first_pcm_ms) : nlohmann::json(nullptr)},
                {"synthesisMs", e.synthesis_ms},
                {"totalMs", e.total_ms},
                {"pcmFrames", e.pcm_frames},
                {"sampleRate", e.sample_rate},
                {"generatedAudioMs", generated_audio_ms(e.pcm_frames, e.sample_rate)},
                {"addons", {
                    {"preparedText", e.addons.prepared_text},
                    {"adaptiveVoice", e.addons.adaptive_voice},
                    {"flashsr", e.addons.flashsr},
                    {"oggOpus", e.addons.ogg_opus},
                    {"emotionPacing", e.addons.emotion_pacing},
                }},
            };
            if (e.storage_failure) item["failureStage"] = to_string(*e.storage_failure);
            list.push_back(std::move(item));
        }
        nlohmann::json spool{
            {"enabled", state.spool_enabled},
            {"writable", state.spool_writable},
            {"activeJobs", state.active_save_jobs},
            {"maxJobs", state.max_save_jobs},
            {"spooledBytes", state.spooled_bytes},
            {"freeBytes", state.spool_free_bytes ? nlohmann::json(*state.spool_free_bytes) : nlohmann::json(nullptr)},
            {"capacityBytes", state.spool_capacity_bytes ? nlohmann::json(*state.spool_capacity_bytes) : nlohmann::json(nullptr)},
        };
        nlohmann::json slots{
            {"activePlay", state.active_play_slots},
            {"maxPlay", state.max_play_slots},
            {"activeDownloads", state.active_download_slots},
            {"maxDownloads", state.max_download_slots},
            {"saveQueueDepth", state.save_queue_depth},
            {"renderingSaveJobs", state.rendering_save_jobs},
            {"activeSaveJobs", state.active_save_jobs},
            {"maxSaveJobs", state.max_save_jobs},
        };
        nlohmann::json counters{
            {"recordedEvents", recorded_events_},
            {"retainedEvents", events_.size()},
            {"evictedEvents", evicted_events_},
            {"play", {
                {"total", play_counts_.total},
                {"completed", play_counts_.completed},
                {"cancelled", play_counts_.cancelled},
                {"failed", play_counts_.failed},
                {"delivery_failed", play_counts_.delivery_failed},
                {"no_speech", play_counts_.no_speech},
                {"rejected_busy", play_counts_.rejected_busy},
            }},
            {"save", {
                {"total", save_counts_.total},
                {"completed", save_counts_.completed},
                {"cancelled", save_counts_.cancelled},
                {"failed", save_counts_.failed},
                {"delivery_failed", save_counts_.delivery_failed},
                {"no_speech", save_counts_.no_speech},
                {"rejected_queue_full", save_counts_.rejected_queue_full},
            }},
            {"downloadsBusyRejected", downloads_busy_rejected_.load(std::memory_order_relaxed)},
            {"spoolUnavailableErrors", spool_unavailable_errors_.load(std::memory_order_relaxed)},
            {"totalPcmFrames", total_pcm_frames_},
            {"totalGeneratedAudioMs", total_generated_audio_ms_},
            {"totalSynthesisMs", total_synthesis_ms_},
            {"addonStages", {
                {"preparedText", addon_counts_.prepared_text},
                {"adaptiveVoice", addon_counts_.adaptive_voice},
                {"flashsr", addon_counts_.flashsr},
                {"oggOpus", addon_counts_.ogg_opus},
                {"emotionPacing", addon_counts_.emotion_pacing},
            }},
        };
        return nlohmann::json{
            {"version", 1},
            {"clock", "monotonic_steady_ms"},
            {"firstPcmScope", "server_pcm_callback_since_accept"},
            {"synthesisScope", "play_engine_call_or_save_render_and_publish"},
            {"activePlaySlots", state.active_play_slots},
            {"saveQueueDepth", state.save_queue_depth},
            {"slots", std::move(slots)},
            {"spool", std::move(spool)},
            {"counters", std::move(counters)},
            {"events", std::move(list)},
        };
    }

    nlohmann::json snapshot(int active_play_slots, std::size_t save_queue_depth) const {
        TimingRuntimeState state;
        state.active_play_slots = active_play_slots;
        state.save_queue_depth = save_queue_depth;
        return snapshot(state);
    }

private:
    struct OperationCounters {
        std::uint64_t total = 0;
        std::uint64_t completed = 0;
        std::uint64_t cancelled = 0;
        std::uint64_t failed = 0;
        std::uint64_t delivery_failed = 0;
        std::uint64_t no_speech = 0;
        std::uint64_t rejected_busy = 0;
        std::uint64_t rejected_queue_full = 0;
    };
    struct AddonStageCounters {
        std::uint64_t prepared_text = 0;
        std::uint64_t adaptive_voice = 0;
        std::uint64_t flashsr = 0;
        std::uint64_t ogg_opus = 0;
        std::uint64_t emotion_pacing = 0;
    };

    mutable std::mutex mutex_;
    std::deque<TimingEvent> events_;
    std::uint64_t recorded_events_ = 0;
    std::uint64_t evicted_events_ = 0;
    OperationCounters play_counts_{};
    OperationCounters save_counts_{};
    AddonStageCounters addon_counts_{};
    std::uint64_t total_pcm_frames_ = 0;
    double total_generated_audio_ms_ = 0.0;
    double total_synthesis_ms_ = 0.0;
    std::atomic<std::uint64_t> downloads_busy_rejected_{0};
    std::atomic<std::uint64_t> spool_unavailable_errors_{0};
};

inline double duration_ms(std::chrono::steady_clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

} // namespace holos
