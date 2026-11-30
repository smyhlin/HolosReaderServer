#pragma once

#include "holos/runtime.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace holos {

enum class OrtProvider {
    cpu,
    cuda,
    openvino_gpu,
    migraphx,
};

struct OrtProviderConfig {
    OrtProvider provider = OrtProvider::cpu;
    int device_id = 0;
    // Explicit OpenVINO GPU device selector (e.g. "GPU", "GPU.0", "GPU.1").
    // Must target a GPU device; CPU/AUTO/HETERO values are rejected to prevent silent CPU fallback.
    std::string openvino_device_type = "GPU";
    bool enable_fp16 = false;
};

inline OrtProvider parse_ort_provider(std::string_view name) {
    if (name == "cpu" || name == "ort-cpu") return OrtProvider::cpu;
    if (name == "cuda" || name == "ort-cuda") return OrtProvider::cuda;
    if (name == "openvino-gpu" || name == "ort-openvino-gpu") return OrtProvider::openvino_gpu;
    if (name == "migraphx" || name == "ort-migraphx") return OrtProvider::migraphx;
    throw RuntimeError("invalid_ort_provider");
}

constexpr std::string_view provider_backend_label(OrtProvider provider) noexcept {
    switch (provider) {
        case OrtProvider::cpu: return "ort-cpu";
        case OrtProvider::cuda: return "ort-cuda";
        case OrtProvider::openvino_gpu: return "ort-openvino-gpu";
        case OrtProvider::migraphx: return "ort-migraphx";
    }
    return "ort-cpu";
}

constexpr bool provider_compiled_in(OrtProvider provider) noexcept {
    switch (provider) {
        case OrtProvider::cpu: return true;
        case OrtProvider::cuda: return true;
        case OrtProvider::openvino_gpu:
#ifdef HOLOS_ENABLE_OPENVINO_GPU
            return true;
#else
            return false;
#endif
        case OrtProvider::migraphx:
#ifdef HOLOS_ENABLE_MIGRAPHX
            return true;
#else
            return false;
#endif
    }
    return false;
}

inline bool valid_openvino_gpu_device(std::string_view device) noexcept {
    if (device.empty() || device.size() > 32) return false;
    if (!device.starts_with("GPU")) return false;
    if (device.size() > 3 && device[3] != '.') return false;
    return std::all_of(device.begin(), device.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '.' || c == '_' || c == '-';
    });
}

inline void validate_provider_config(const OrtProviderConfig& config) {
    switch (config.provider) {
        case OrtProvider::cpu:
            return;
        case OrtProvider::cuda:
            if (config.device_id < 0) throw RuntimeError("invalid_ort_cuda_device");
            return;
        case OrtProvider::openvino_gpu:
            if (!valid_openvino_gpu_device(config.openvino_device_type))
                throw RuntimeError("invalid_ort_openvino_device");
            if (!provider_compiled_in(OrtProvider::openvino_gpu))
                throw RuntimeError("ort_openvino_gpu_disabled");
            return;
        case OrtProvider::migraphx:
            if (config.device_id < 0) throw RuntimeError("invalid_ort_migraphx_device");
            if (!provider_compiled_in(OrtProvider::migraphx))
                throw RuntimeError("ort_migraphx_disabled");
            return;
    }
    throw RuntimeError("invalid_ort_provider");
}

inline std::string describe_provider_device(const OrtProviderConfig& config) {
    switch (config.provider) {
        case OrtProvider::cpu:
            return "cpu";
        case OrtProvider::cuda:
            return "cuda:" + std::to_string(config.device_id);
        case OrtProvider::openvino_gpu:
            return "openvino:" + config.openvino_device_type;
        case OrtProvider::migraphx:
            return "migraphx:" + std::to_string(config.device_id);
    }
    return "cpu";
}

// Shared ONNX Runtime provider entrypoint behind the existing Runtime contract.
// Defaults to CPU; GPU providers fail fast on disabled build flag, invalid device,
// missing runtime library, or missing GPU execution provider/adapter (never silently falling back to CPU).
std::unique_ptr<Runtime> open_ort_runtime(const std::filesystem::path& assets,
                                          const std::filesystem::path& library,
                                          unsigned threads,
                                          const OrtProviderConfig& config);

} // namespace holos
