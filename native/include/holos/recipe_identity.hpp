#pragma once

#include "holos/gateway.hpp"
#include "holos/runtime.hpp"
#include "holos/speech.hpp"

#include <string>
#include <string_view>

namespace holos {

inline std::string holos_preset_name(HolosPreset preset) {
    return preset == HolosPreset::haska ? std::string("haska")
                                        : "speaker" + std::to_string(static_cast<int>(preset));
}

inline std::string holos_voice_id(HolosPreset preset) {
    return preset == HolosPreset::speaker84 ? std::string(voice_id)
                                            : "holos-uk-" + holos_preset_name(preset);
}

// Normalizes CLI/config backend names and aliases to one canonical runtime backend label
// so aliases of the same effective runtime (e.g. "cpu" and "ort-cpu") always yield
// identical backend labels and recipe identities.
inline std::string_view canonical_holos_backend(std::string_view backend) {
    if (backend.empty() || backend == "cpu" || backend == "ort-cpu") return "ort-cpu";
    if (backend == "cuda" || backend == "ort-cuda") return "ort-cuda";
    if (backend == "openvino-gpu" || backend == "ort-openvino-gpu") return "ort-openvino-gpu";
    if (backend == "migraphx" || backend == "ort-migraphx") return "ort-migraphx";
    if (backend == "triton" || backend == "triton-ort") return "triton-ort";
    if (backend == "triton-cuda" || backend == "triton-ort-cuda") return "triton-ort-cuda";
    if (backend == "triton-ort-cuda-batch") return "triton-ort-cuda-batch";
    throw RuntimeError("unsupported_recipe_backend");
}

// Deterministic recipe suffix for preset voices.
// Preserves established ort-cpu (no suffix), triton-ort (-triton before revision),
// triton-ort-cuda (-triton-cuda), and triton-ort-cuda-batch (-triton-cuda-batch) keys,
// while giving local ORT GPU providers distinct, truthful recipe identities.
inline std::string_view preset_provider_recipe_suffix(std::string_view canonical_backend) {
    if (canonical_backend == "ort-cpu" || canonical_backend == "triton-ort") return {};
    if (canonical_backend == "triton-ort-cuda") return "-triton-cuda";
    if (canonical_backend == "triton-ort-cuda-batch") return "-triton-cuda-batch";
    if (canonical_backend == "ort-cuda") return "-ort-cuda";
    if (canonical_backend == "ort-openvino-gpu") return "-ort-openvino-gpu";
    if (canonical_backend == "ort-migraphx") return "-ort-migraphx";
    throw RuntimeError("unsupported_recipe_backend");
}

// Leave room for the embedding digest, mixed-rate and offline transition suffixes within 128 bytes.
inline std::string_view private_provider_recipe_tag(std::string_view canonical_backend) {
    if (canonical_backend == "triton-ort-cuda") return "-cu";
    if (canonical_backend == "triton-ort-cuda-batch") return "-cub";
    if (canonical_backend == "triton-ort") return "-tr";
    if (canonical_backend == "ort-cuda") return "-ocu";
    if (canonical_backend == "ort-openvino-gpu") return "-ovg";
    if (canonical_backend == "ort-migraphx") return "-mgx";
    throw RuntimeError("unsupported_recipe_backend");
}

inline std::string holos_preset_recipe(HolosPreset preset,
                                       std::string_view backend,
                                       bool stress,
                                       bool flash,
                                       bool int8 = false) {
    const auto canonical = canonical_holos_backend(backend);
    std::string recipe = std::string(int8 ? "holos-int8-" : "holos-fp32-") + holos_preset_name(preset);
    if (flash) {
        if (canonical == "triton-ort") recipe += "-triton";
        recipe += "-flashsr-pcm16-r3";
    } else {
        if (canonical == "triton-ort") recipe += "-triton";
        if (stress) recipe += "-stress";
        recipe += "-r4";
    }
    recipe += preset_provider_recipe_suffix(canonical);
    return recipe;
}

inline std::string holos_private_voice_recipe(std::string_view base_recipe,
                                              std::string_view backend,
                                              bool flash,
                                              bool int8 = false) {
    const auto canonical = canonical_holos_backend(backend);
    std::string recipe(base_recipe);
    if (canonical == "ort-cpu") {
        if (flash) recipe += "-flash";
        recipe += int8 ? "-int8" : "-fp32";
        recipe += flash ? "-r3" : "-r4";
    } else {
        recipe += private_provider_recipe_tag(canonical);
        recipe += flash ? "48-r3" : "24-r4";
    }
    return recipe;
}

inline constexpr std::string_view adaptive_offline_transition_tag = "-vt135";

inline std::string adaptive_offline_voice_recipe(std::string_view base_recipe) {
    if (base_recipe.ends_with(adaptive_offline_transition_tag)) {
        return std::string(base_recipe);
    }
    return std::string(base_recipe) + std::string(adaptive_offline_transition_tag);
}

} // namespace holos
