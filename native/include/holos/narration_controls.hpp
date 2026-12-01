#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace holos {

inline constexpr int narration_controls_version = 1;
inline constexpr std::string_view narration_controls_recipe = "narration-controls-v1";
inline constexpr std::string_view narration_controls_plan_prefix = "holos-narration-controls-plan-v1\n";
inline constexpr double narration_rate_min = 0.5;
inline constexpr double narration_rate_max = 2.0;
inline constexpr double narration_effective_speed_min = 0.5;
inline constexpr double narration_effective_speed_max = 2.5;
inline constexpr unsigned narration_break_max_ms = 2000;

struct NarrationControlSupport {
    bool rate = true;
    bool break_ms = true;
};

struct NarrationControl {
    bool active = false;
    bool has_rate = false;
    unsigned rate_milli = 1000;
    bool has_break_ms = false;
    unsigned break_ms = 0;
};

inline float effective_narration_speed(double base_speed, const NarrationControl& control) noexcept {
    const double scale = control.has_rate ? static_cast<double>(control.rate_milli) / 1000.0 : 1.0;
    const double scaled = std::clamp(base_speed * scale,
                                     narration_effective_speed_min,
                                     narration_effective_speed_max);
    return static_cast<float>(scaled);
}

inline std::string live_narration_control_recipe(const NarrationControl& control) {
    std::string out(narration_controls_recipe);
    if (control.has_rate) {
        out += "-r";
        out += std::to_string(control.rate_milli);
    }
    if (control.has_break_ms) {
        out += "-b";
        out += std::to_string(control.break_ms);
    }
    return out;
}

inline std::size_t narration_break_samples(unsigned break_ms, int sample_rate) noexcept {
    if (break_ms == 0 || sample_rate <= 0) return 0;
    return (static_cast<std::size_t>(sample_rate) * static_cast<std::size_t>(break_ms)) / 1000u;
}

template <typename EmitFn, typename CancelFn>
inline bool emit_narration_break(unsigned break_ms, int sample_rate, EmitFn&& emit, CancelFn&& cancelled) {
    std::size_t remaining = narration_break_samples(break_ms, sample_rate);
    if (remaining == 0) return true;
    static constexpr std::array<std::int16_t, 4096> zeros{};
    while (remaining > 0) {
        if (cancelled()) return false;
        const auto chunk = std::min(remaining, zeros.size());
        if (!emit(std::span<const std::int16_t>(zeros.data(), chunk))) return false;
        remaining -= chunk;
    }
    return true;
}

} // namespace holos
