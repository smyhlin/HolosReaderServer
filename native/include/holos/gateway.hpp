#pragma once

#include "holos/narration_controls.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>
#include "holos/profile_registry.hpp"

namespace holos {

class ContextualStress;
class LibrarySearchStore;
class OpdsCatalog;
class VoiceEnrollment;
struct PrivateVoice;

struct OwnerAuthEntry {
    std::string id;
    std::string display_name;
    std::string role = "owner";
    std::vector<std::string> tokens;
    bool revoked = false;
};

// Loads C11-compatible multi-owner JSON config (version 1, owners[].id/token(s)/role/revoked).
std::vector<OwnerAuthEntry> load_owners_file(const std::string& path);
inline constexpr std::string_view voice_id = "holos-uk";
inline constexpr int sample_rate = 24000;

inline constexpr std::string_view prepared_text_mode = "reader-prepared-v1";
inline constexpr std::string_view flashsr_addon_id = "flashsr";

enum class EngineResult { completed, cancelled, failed };
struct GatewayState;
namespace research { struct EmotionExperiment; class ParagraphPacing; }

struct TimingSpan {
    std::size_t utf16_start = 0;
    std::size_t utf16_end = 0;
    std::uint64_t start_frame = 0;
    std::uint64_t end_frame = 0;
};

class PcmSink {
public:
    PcmSink(std::function<bool()> cancelled, std::function<bool(std::span<const std::int16_t>)> send,
            std::function<void(TimingSpan)> on_span = {});
    bool cancelled() const;
    // Submit one nonempty PCM frame, up to 8 seconds, in native int16_t.
    // Call cancelled() between native windows; false from send() ends the job.
    bool send(std::span<const std::int16_t> samples);
    // Optional exact timing span emitted by engines that synthesize discrete speech spans.
    void emit_span(TimingSpan span);
    PcmSink(const PcmSink&) = delete;
    PcmSink& operator=(const PcmSink&) = delete;
private:
    friend struct GatewayState;
    friend class Jobs;
    std::function<bool()> cancelled_;
    std::function<bool(std::span<const std::int16_t>)> send_;
    std::function<void(TimingSpan)> on_span_;
};

class Engine {
public:
    virtual std::string_view voice() const noexcept { return voice_id; }
    virtual std::string_view recipe() const noexcept { return "holos-fp32-speaker84-r2"; }
    virtual std::string_view model_id() const noexcept { return {}; }
    virtual int rate() const noexcept { return sample_rate; }
    virtual ~Engine() = default;
    // Return a fixed, non-sensitive provider label. Do not log input or derived data.
    virtual std::string_view backend() const noexcept = 0;
    // Verified offline Save timing granularity advertised in /v1/capabilities ("block", "sentence", "word").
    virtual std::string_view offline_timing_granularity() const noexcept { return "block"; }
    // A successful run without output returns HTTP 422.
    virtual bool supports_prepared_text() const noexcept { return false; }
    virtual bool valid_prepared_text(std::string_view) const { return false; }
    virtual NarrationControlSupport narration_control_support(bool /*is_live*/) const noexcept {
        return {true, true};
    }
    virtual EngineResult synthesize_prepared(std::string_view, float, PcmSink&) { return EngineResult::failed; }
    virtual EngineResult synthesize(std::string_view text, float speed, PcmSink& sink) = 0;
};

// Alternate presets are opt-in and immutable for a running gateway. The
// existing default engine is added to each eligible prepared voice catalog.
struct AdaptiveEngines {
    std::vector<std::shared_ptr<Engine>> live;
    std::vector<std::shared_ptr<Engine>> offline;
};

struct AudioAddonEngines {
    // Optional verified single-voice FlashSR profile for each operation.
    std::shared_ptr<Engine> flash_live;
    std::shared_ptr<Engine> flash_offline;
    // Alternate profiles paired to exactly the existing adaptive preset IDs.
    AdaptiveEngines flash_adaptive;
    std::shared_ptr<research::EmotionExperiment> emotion; // Experimental binary only; otherwise rejected.
    std::shared_ptr<ContextualStress> contextual_stress;
    std::shared_ptr<research::ParagraphPacing> paragraph_pacing;
    // Optional owner-only voice registry, with shared live and offline Holos engines.
    std::shared_ptr<VoiceEnrollment> voice_enrollment;
    std::function<std::shared_ptr<Engine>(const PrivateVoice&, bool offline, bool flash)> private_voice;
    // Optional read-only OPDS 1.2 catalog for an operator-owned EPUB directory. Off by default.
    std::shared_ptr<OpdsCatalog> opds_catalog;
    // Optional owner-scoped library search & annotation export store (#25, #29). Off by default.
    std::shared_ptr<LibrarySearchStore> search_store;
    // Optional multi-owner credentials compatible with C11 --owners-file. Empty uses single token.
    std::vector<OwnerAuthEntry> owners;
    // Opt-in sanitized monotonic timing diagnostics (/v1/diagnostics/timings). Off by default.
    bool timing_diagnostics = false;
    // Optional overrides (ms) for socket I/O stall timeout and per-request connection deadline.
    // Zero keeps production defaults (10s stall timeout, 120s connection deadline).
    std::uint32_t io_timeout_ms = 0;
    std::uint32_t connection_timeout_ms = 0;
    // Model activation, warmup, and memory budget metadata for ProfileRegistry.
    std::string profile_id;
    bool warmed = true;
    double init_ms = 0.0;
    double warmup_ms = 0.0;
    std::uint64_t memory_budget_bytes = 0;
    std::function<MemorySnapshot()> memory_reader;
};

class Gateway {
public:
    Gateway(std::string_view bind, std::uint16_t port, std::string_view token,
            std::shared_ptr<Engine> engine, std::shared_ptr<Engine> offline = {},
            AdaptiveEngines adaptive = {}, AudioAddonEngines addons = {});
    ~Gateway();
    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;
    std::uint16_t port() const noexcept;
    void serve();
    // Thread-safe; not async-signal-safe. The caller must join the serving
    // thread before destroying the Gateway.
    void stop() noexcept;
    std::shared_ptr<const ProfileGeneration> active_profile() const;
    std::shared_ptr<const ProfileGeneration> stage_and_activate(std::function<ProfileGeneration()> loader);
    std::size_t retire_under_pressure();
    ProfileDiagnosticsSnapshot profile_diagnostics() const;
private:
    int listener_ = -1;
    std::uint16_t port_ = 0;
    std::shared_ptr<GatewayState> state_;
};

} // namespace holos
