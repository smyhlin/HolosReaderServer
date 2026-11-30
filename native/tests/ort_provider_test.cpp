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

} // namespace

int main() {
    try {
        test_provider_parsing_and_labels();
        test_negative_vendor_fail_fast();
        std::cout << "ORT provider selector contract checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
