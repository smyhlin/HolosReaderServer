#pragma once

#include "holos/runtime.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <memory>
#include <optional>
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
    // Enable OpenVINO dynamic shapes by default: all four HolosTTS ONNX graphs
    // (encoder, prosody, source, decoder_window) use symbolic dynamic sequence,
    // frame, and streaming-window dimensions that vary per utterance and window.
    bool openvino_enable_dynamic_shapes = true;
    bool int8 = false;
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

constexpr unsigned char openvino_dynamic_shapes_flag(const OrtProviderConfig& config) noexcept {
    return config.openvino_enable_dynamic_shapes ? 1 : 0;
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

enum class ServerBackend {
    ort_cpu,
    ort_cuda,
    ort_openvino_gpu,
    ort_migraphx,
    triton_cpu,
    triton_cuda,
};

struct ServerBackendCapabilities {
    ServerBackend backend = ServerBackend::ort_cpu;
    std::optional<OrtProvider> ort_provider = OrtProvider::cpu;
    std::string_view canonical_cli = "cpu";
    bool is_local_ort = true;
    bool is_local_cpu = true;
    bool is_remote_triton = false;
    bool is_triton_cuda = false;
    bool supports_prepared_addons = true;
    bool supports_supertonic = true;
    bool supports_operator_local_emotion = true;
    bool supports_decoder_batch = false;
};

inline ServerBackend parse_server_backend(std::string_view name) {
    if (name == "cpu" || name == "ort-cpu") return ServerBackend::ort_cpu;
    if (name == "cuda" || name == "ort-cuda") return ServerBackend::ort_cuda;
    if (name == "openvino-gpu" || name == "ort-openvino-gpu") return ServerBackend::ort_openvino_gpu;
    if (name == "migraphx" || name == "ort-migraphx") return ServerBackend::ort_migraphx;
    if (name == "triton") return ServerBackend::triton_cpu;
    if (name == "triton-cuda") return ServerBackend::triton_cuda;
    throw RuntimeError("invalid_backend");
}

constexpr ServerBackendCapabilities describe_server_backend(ServerBackend backend) noexcept {
    switch (backend) {
        case ServerBackend::ort_cpu:
            return {
                .backend = ServerBackend::ort_cpu,
                .ort_provider = OrtProvider::cpu,
                .canonical_cli = "cpu",
                .is_local_ort = true,
                .is_local_cpu = true,
                .is_remote_triton = false,
                .is_triton_cuda = false,
                .supports_prepared_addons = true,
                .supports_supertonic = true,
                .supports_operator_local_emotion = true,
                .supports_decoder_batch = false,
            };
        case ServerBackend::ort_cuda:
            return {
                .backend = ServerBackend::ort_cuda,
                .ort_provider = OrtProvider::cuda,
                .canonical_cli = "cuda",
                .is_local_ort = true,
                .is_local_cpu = false,
                .is_remote_triton = false,
                .is_triton_cuda = false,
                .supports_prepared_addons = true,
                .supports_supertonic = false,
                .supports_operator_local_emotion = false,
                .supports_decoder_batch = false,
            };
        case ServerBackend::ort_openvino_gpu:
            return {
                .backend = ServerBackend::ort_openvino_gpu,
                .ort_provider = OrtProvider::openvino_gpu,
                .canonical_cli = "openvino-gpu",
                .is_local_ort = true,
                .is_local_cpu = false,
                .is_remote_triton = false,
                .is_triton_cuda = false,
                .supports_prepared_addons = true,
                .supports_supertonic = false,
                .supports_operator_local_emotion = false,
                .supports_decoder_batch = false,
            };
        case ServerBackend::ort_migraphx:
            return {
                .backend = ServerBackend::ort_migraphx,
                .ort_provider = OrtProvider::migraphx,
                .canonical_cli = "migraphx",
                .is_local_ort = true,
                .is_local_cpu = false,
                .is_remote_triton = false,
                .is_triton_cuda = false,
                .supports_prepared_addons = true,
                .supports_supertonic = false,
                .supports_operator_local_emotion = false,
                .supports_decoder_batch = false,
            };
        case ServerBackend::triton_cpu:
            return {
                .backend = ServerBackend::triton_cpu,
                .ort_provider = std::nullopt,
                .canonical_cli = "triton",
                .is_local_ort = false,
                .is_local_cpu = false,
                .is_remote_triton = true,
                .is_triton_cuda = false,
                .supports_prepared_addons = false,
                .supports_supertonic = false,
                .supports_operator_local_emotion = false,
                .supports_decoder_batch = false,
            };
        case ServerBackend::triton_cuda:
            return {
                .backend = ServerBackend::triton_cuda,
                .ort_provider = std::nullopt,
                .canonical_cli = "triton-cuda",
                .is_local_ort = false,
                .is_local_cpu = false,
                .is_remote_triton = true,
                .is_triton_cuda = true,
                .supports_prepared_addons = true,
                .supports_supertonic = false,
                .supports_operator_local_emotion = false,
                .supports_decoder_batch = true,
            };
    }
    return {};
}

// Shared ONNX Runtime provider entrypoint behind the existing Runtime contract.
// Defaults to CPU; GPU providers fail fast on disabled build flag, invalid device,
// missing runtime library, or missing GPU execution provider/adapter (never silently falling back to CPU).
std::unique_ptr<Runtime> open_ort_runtime(const std::filesystem::path& assets,
                                          const std::filesystem::path& library,
                                          unsigned threads,
                                          const OrtProviderConfig& config);

} // namespace holos
