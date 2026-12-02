#include "holos/ort_cpu.hpp"
#include "holos/ort_provider.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

void require(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error(std::string(reason));
}

void expect_runtime_error(const auto& fn, std::string_view expected_code, std::string_view context) {
    try {
        fn();
    } catch (const holos::RuntimeError& e) {
        require(std::string_view(e.what()) == expected_code,
                std::string(context) + ": expected " + std::string(expected_code) +
                ", got " + std::string(e.what()));
        return;
    }
    throw std::runtime_error(std::string(context) + ": expected RuntimeError(" +
                             std::string(expected_code) + "), but succeeded");
}

void test_provider_parsing_and_labels() {
    // CPU default
    holos::OrtProviderConfig default_cfg;
    require(default_cfg.provider == holos::OrtProvider::cpu, "default provider must be cpu");
    require(holos::parse_ort_provider("cpu") == holos::OrtProvider::cpu, "parse cpu");
    require(holos::parse_ort_provider("ort-cpu") == holos::OrtProvider::cpu, "parse ort-cpu");
    require(holos::provider_backend_label(holos::OrtProvider::cpu) == "ort-cpu", "cpu backend label");
    require(holos::describe_provider_device(default_cfg) == "cpu", "cpu device label");
    require(holos::provider_compiled_in(holos::OrtProvider::cpu), "cpu always compiled in");
    holos::validate_provider_config(default_cfg);

    // CUDA (#44) remains valid
    require(holos::parse_ort_provider("cuda") == holos::OrtProvider::cuda, "parse cuda");
    require(holos::parse_ort_provider("ort-cuda") == holos::OrtProvider::cuda, "parse ort-cuda");
    require(holos::provider_backend_label(holos::OrtProvider::cuda) == "ort-cuda", "cuda backend label");
    require(holos::provider_compiled_in(holos::OrtProvider::cuda), "cuda remains valid");
    holos::OrtProviderConfig cuda_cfg;
    cuda_cfg.provider = holos::OrtProvider::cuda;
    cuda_cfg.device_id = 1;
    require(holos::describe_provider_device(cuda_cfg) == "cuda:1", "cuda device label");
    holos::validate_provider_config(cuda_cfg);

    cuda_cfg.device_id = -1;
    expect_runtime_error([&] { holos::validate_provider_config(cuda_cfg); },
                         "invalid_ort_cuda_device", "negative cuda device");

    // OpenVINO GPU (Intel Arc) parsing & explicit device reporting
    require(holos::parse_ort_provider("openvino-gpu") == holos::OrtProvider::openvino_gpu, "parse openvino-gpu");
    require(holos::parse_ort_provider("ort-openvino-gpu") == holos::OrtProvider::openvino_gpu, "parse ort-openvino-gpu");
    require(holos::provider_backend_label(holos::OrtProvider::openvino_gpu) == "ort-openvino-gpu", "openvino backend label");
    holos::OrtProviderConfig ov_cfg;
    ov_cfg.provider = holos::OrtProvider::openvino_gpu;
    ov_cfg.openvino_device_type = "GPU.0";
    require(holos::describe_provider_device(ov_cfg) == "openvino:GPU.0", "openvino device label");

    // MIGraphX (AMD Radeon) parsing & explicit device reporting
    require(holos::parse_ort_provider("migraphx") == holos::OrtProvider::migraphx, "parse migraphx");
    require(holos::parse_ort_provider("ort-migraphx") == holos::OrtProvider::migraphx, "parse ort-migraphx");
    require(holos::provider_backend_label(holos::OrtProvider::migraphx) == "ort-migraphx", "migraphx backend label");
    holos::OrtProviderConfig mgx_cfg;
    mgx_cfg.provider = holos::OrtProvider::migraphx;
    mgx_cfg.device_id = 2;
    require(holos::describe_provider_device(mgx_cfg) == "migraphx:2", "migraphx device label");

    // Reject unknown providers
    expect_runtime_error([] { (void)holos::parse_ort_provider("directml"); },
                         "invalid_ort_provider", "unknown provider");
    expect_runtime_error([] { (void)holos::parse_ort_provider(""); },
                         "invalid_ort_provider", "empty provider");
}

void test_openvino_dynamic_shapes_policy() {
    // Default config must enable OpenVINO dynamic shapes so HolosTTS dynamic
    // sequence/frame/window dimensions are not artificially blocked by a hardcoded 0.
    holos::OrtProviderConfig default_cfg;
    require(default_cfg.openvino_enable_dynamic_shapes,
            "default OrtProviderConfig must enable OpenVINO dynamic shapes");
    require(holos::openvino_dynamic_shapes_flag(default_cfg) == 1,
            "default openvino_dynamic_shapes_flag must be 1");

    holos::OrtProviderConfig ov_cfg;
    ov_cfg.provider = holos::OrtProvider::openvino_gpu;
    ov_cfg.openvino_device_type = "GPU.0";
    require(ov_cfg.openvino_enable_dynamic_shapes,
            "openvino_gpu config must enable dynamic shapes by default");
    require(holos::openvino_dynamic_shapes_flag(ov_cfg) == 1,
            "openvino_gpu default dynamic shapes flag must be 1");

    // Explicit opt-out remains representable for A/B hardware qualification while
    // preserving strict GPU-only device validation.
    ov_cfg.openvino_enable_dynamic_shapes = false;
    require(holos::openvino_dynamic_shapes_flag(ov_cfg) == 0,
            "explicit openvino_enable_dynamic_shapes=false must map to 0");
#ifdef HOLOS_ENABLE_OPENVINO_GPU
    holos::validate_provider_config(ov_cfg);
#else
    expect_runtime_error([&] { holos::validate_provider_config(ov_cfg); },
                         "ort_openvino_gpu_disabled",
                         "openvino disabled fail-fast with dynamic_shapes=false");
#endif

    // Enabling dynamic shapes must never relax strict GPU-only device validation.
    ov_cfg.openvino_enable_dynamic_shapes = true;
    ov_cfg.openvino_device_type = "CPU";
    expect_runtime_error([&] { holos::validate_provider_config(ov_cfg); },
                         "invalid_ort_openvino_device",
                         "dynamic shapes enabled must still reject CPU device");
}

void test_negative_vendor_fail_fast() {
    // OpenVINO GPU must reject CPU/AUTO/HETERO devices to prevent silent CPU fallback.
    for (std::string_view bad : {"CPU", "AUTO", "HETERO:GPU,CPU", "GPU_INVALID", "", "GPU;rm"}) {
        holos::OrtProviderConfig cfg;
        cfg.provider = holos::OrtProvider::openvino_gpu;
        cfg.openvino_device_type = std::string(bad);
        expect_runtime_error([&] { holos::validate_provider_config(cfg); },
                             "invalid_ort_openvino_device", "bad openvino device " + std::string(bad));
    }

    // MIGraphX must reject negative device IDs.
    {
        holos::OrtProviderConfig cfg;
        cfg.provider = holos::OrtProvider::migraphx;
        cfg.device_id = -1;
        expect_runtime_error([&] { holos::validate_provider_config(cfg); },
                             "invalid_ort_migraphx_device", "negative migraphx device");
    }

    // Negative fail-fast on missing build opt-in OR missing runtime library.
    const std::filesystem::path missing_assets = "/nonexistent/holos-assets";
    const std::filesystem::path missing_ort = "/nonexistent/libonnxruntime.so";

    {
        holos::OrtProviderConfig ov_cfg;
        ov_cfg.provider = holos::OrtProvider::openvino_gpu;
        ov_cfg.openvino_device_type = "GPU.0";
#ifdef HOLOS_ENABLE_OPENVINO_GPU
        require(holos::provider_compiled_in(holos::OrtProvider::openvino_gpu), "openvino compiled in");
        holos::validate_provider_config(ov_cfg);
        expect_runtime_error([&] { holos::open_ort_runtime(missing_assets, missing_ort, 1, ov_cfg); },
                             "ort_runtime_load_failed", "openvino missing runtime");
#else
        require(!holos::provider_compiled_in(holos::OrtProvider::openvino_gpu), "openvino disabled by default");
        expect_runtime_error([&] { holos::open_ort_runtime(missing_assets, missing_ort, 1, ov_cfg); },
                             "ort_openvino_gpu_disabled", "openvino disabled fail-fast");
#endif
    }

    {
        holos::OrtProviderConfig mgx_cfg;
        mgx_cfg.provider = holos::OrtProvider::migraphx;
        mgx_cfg.device_id = 0;
#ifdef HOLOS_ENABLE_MIGRAPHX
        require(holos::provider_compiled_in(holos::OrtProvider::migraphx), "migraphx compiled in");
        holos::validate_provider_config(mgx_cfg);
        expect_runtime_error([&] { holos::open_ort_runtime(missing_assets, missing_ort, 1, mgx_cfg); },
                             "ort_runtime_load_failed", "migraphx missing runtime");
#else
        require(!holos::provider_compiled_in(holos::OrtProvider::migraphx), "migraphx disabled by default");
        expect_runtime_error([&] { holos::open_ort_runtime(missing_assets, missing_ort, 1, mgx_cfg); },
                             "ort_migraphx_disabled", "migraphx disabled fail-fast");
#endif
    }

    // CPU missing runtime also fails fast cleanly.
    expect_runtime_error([&] { holos::open_ort_cpu(missing_assets, missing_ort, 1); },
                         "ort_runtime_load_failed", "cpu missing runtime");
}

void test_server_backend_spelling_and_capabilities() {
    struct SpellingRow {
        std::string_view spelling;
        holos::ServerBackend canonical;
        std::optional<holos::OrtProvider> ort_provider;
        std::string_view canonical_cli;
        bool is_local_ort;
        bool is_local_cpu;
        bool is_remote_triton;
        bool is_triton_cuda;
        bool supports_prepared_addons;
        bool supports_supertonic;
        bool supports_operator_local_emotion;
        bool supports_decoder_batch;
    };

    const SpellingRow rows[] = {
        {"cpu", holos::ServerBackend::ort_cpu, holos::OrtProvider::cpu, "cpu",
         true, true, false, false, true, true, true, false},
        {"ort-cpu", holos::ServerBackend::ort_cpu, holos::OrtProvider::cpu, "cpu",
         true, true, false, false, true, true, true, false},
        {"cuda", holos::ServerBackend::ort_cuda, holos::OrtProvider::cuda, "cuda",
         true, false, false, false, true, false, false, false},
        {"ort-cuda", holos::ServerBackend::ort_cuda, holos::OrtProvider::cuda, "cuda",
         true, false, false, false, true, false, false, false},
        {"openvino-gpu", holos::ServerBackend::ort_openvino_gpu, holos::OrtProvider::openvino_gpu, "openvino-gpu",
         true, false, false, false, true, false, false, false},
        {"ort-openvino-gpu", holos::ServerBackend::ort_openvino_gpu, holos::OrtProvider::openvino_gpu, "openvino-gpu",
         true, false, false, false, true, false, false, false},
        {"migraphx", holos::ServerBackend::ort_migraphx, holos::OrtProvider::migraphx, "migraphx",
         true, false, false, false, true, false, false, false},
        {"ort-migraphx", holos::ServerBackend::ort_migraphx, holos::OrtProvider::migraphx, "migraphx",
         true, false, false, false, true, false, false, false},
        {"triton", holos::ServerBackend::triton_cpu, std::nullopt, "triton",
         false, false, true, false, false, false, false, false},
        {"triton-cuda", holos::ServerBackend::triton_cuda, std::nullopt, "triton-cuda",
         false, false, true, true, true, false, false, true},
    };

    for (const auto& row : rows) {
        const auto parsed = holos::parse_server_backend(row.spelling);
        require(parsed == row.canonical, "canonical backend mismatch for " + std::string(row.spelling));
        const auto caps = holos::describe_server_backend(parsed);
        require(caps.backend == row.canonical, "caps.backend mismatch for " + std::string(row.spelling));
        require(caps.ort_provider == row.ort_provider, "ort_provider mismatch for " + std::string(row.spelling));
        require(caps.canonical_cli == row.canonical_cli, "canonical_cli mismatch for " + std::string(row.spelling));
        require(caps.is_local_ort == row.is_local_ort, "is_local_ort mismatch for " + std::string(row.spelling));
        require(caps.is_local_cpu == row.is_local_cpu, "is_local_cpu mismatch for " + std::string(row.spelling));
        require(caps.is_remote_triton == row.is_remote_triton, "is_remote_triton mismatch for " + std::string(row.spelling));
        require(caps.is_triton_cuda == row.is_triton_cuda, "is_triton_cuda mismatch for " + std::string(row.spelling));
        require(caps.supports_prepared_addons == row.supports_prepared_addons,
                "supports_prepared_addons mismatch for " + std::string(row.spelling));
        require(caps.supports_supertonic == row.supports_supertonic,
                "supports_supertonic mismatch for " + std::string(row.spelling));
        require(caps.supports_operator_local_emotion == row.supports_operator_local_emotion,
                "supports_operator_local_emotion mismatch for " + std::string(row.spelling));
        require(caps.supports_decoder_batch == row.supports_decoder_batch,
                "supports_decoder_batch mismatch for " + std::string(row.spelling));
    }

    for (std::string_view invalid : {"", "directml", "rocm", "CPU", "ORT-CPU", "triton-ort", "triton-ort-cuda"}) {
        expect_runtime_error([&] { (void)holos::parse_server_backend(invalid); },
                             "invalid_backend", "invalid server backend " + std::string(invalid));
    }
}

} // namespace

int main() {
    try {
        test_provider_parsing_and_labels();
        test_openvino_dynamic_shapes_policy();
        test_server_backend_spelling_and_capabilities();
        test_negative_vendor_fail_fast();
        std::cout << "ORT provider selector contract checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
