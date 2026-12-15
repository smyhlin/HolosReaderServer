#pragma once

#include <chrono>
#include <cstddef>
#include <initializer_list>

namespace holos {

struct WorkerWarmup {
    std::size_t presets = 0;
    std::size_t probes = 0;
    double ms = 0;
};

struct WarmupCoverage {
    WorkerWarmup live, offline, mixed_live, mixed_offline, flash_live, flash_offline;
};

// Startup is serial. Subtract only completed synthesis intervals from setup time.
template<class Clock = std::chrono::steady_clock>
class ModelStartup {
    using Milliseconds = std::chrono::duration<double, std::milli>;
    const typename Clock::time_point started_ = Clock::now();
    typename Clock::duration elapsed_{};
    bool enabled_;
public:
    WarmupCoverage coverage;

    explicit ModelStartup(bool enabled) : enabled_(enabled) {}

    template<class Probe>
    void preset(WorkerWarmup& worker, bool selected, Probe probe) {
        ++worker.presets;
        if (!enabled_ || !selected) return;
        const auto start = Clock::now();
        probe(); // A failed render throws and prevents publication.
        const auto elapsed = Clock::now() - start;
        elapsed_ += elapsed;
        worker.ms += Milliseconds(elapsed).count();
        ++worker.probes;
    }

    template<class Metadata>
    void publish(Metadata& out) const {
        out.init_ms = Milliseconds(Clock::now() - started_ - elapsed_).count();
        out.warmup_ms = Milliseconds(elapsed_).count();
        out.warmup = coverage;
        out.warmed = coverage.live.probes != 0;
        for (const auto* worker : {&coverage.offline, &coverage.mixed_live, &coverage.mixed_offline,
                                   &coverage.flash_live, &coverage.flash_offline}) {
            if (worker->presets && !worker->probes) out.warmed = false;
        }
    }
};

} // namespace holos
