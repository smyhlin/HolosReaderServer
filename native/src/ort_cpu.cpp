#include "holos/ort_cpu.hpp"
#include "holos/assets.hpp"
#include "ort_api.hpp"

#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <array>
#include <dlfcn.h>
#include <mutex>

namespace holos {
void bind_api(const std::filesystem::path& path) {
    static std::once_flag once;
    std::call_once(once, [&] {
        // The main program keeps this library loaded until process exit. ORT's
        // wrappers share its API table and it must outlive all ORT values.
        auto* library = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
        if (!library) throw RuntimeError("ort_runtime_load_failed");
        using GetApi = const OrtApiBase* (*)();
        const auto get_api = reinterpret_cast<GetApi>(dlsym(library,"OrtGetApiBase"));
        const auto api = get_api ? get_api()->GetApi(ORT_API_VERSION) : nullptr;
        if (!api) { dlclose(library); throw RuntimeError("ort_runtime_abi_mismatch"); }
        Ort::InitApi(api);
    });
}
namespace {
class OrtRuntime final : public Runtime {
    Ort::Env env_{ORT_LOGGING_LEVEL_FATAL, "holos-ort"};
    std::vector<Ort::Session> sessions_;
    std::string_view backend_;
    std::string device_;
public:
    OrtRuntime(const std::filesystem::path& assets, unsigned threads, const OrtProviderConfig& config)
        : backend_(provider_backend_label(config.provider)),
          device_(describe_provider_device(config)) {
        env_.DisableTelemetryEvents();
        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(static_cast<int>(threads));
        options.SetInterOpNumThreads(1);
        options.AddConfigEntry("session.intra_op.allow_spinning","0");
        options.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
        if (config.provider != OrtProvider::cpu && config.provider != OrtProvider::cuda) {
            // Never silently fall back to CPU when an explicit GPU provider was requested.
            // CUDA EP already hard-fails in AppendExecutionProvider_CUDA_V2 when unavailable,
            // while Holos ONNX graphs keep lightweight scalar/shape nodes on CPU EP.
            options.AddConfigEntry("session.disable_cpu_ep_fallback", "1");
        }
        switch (config.provider) {
            case OrtProvider::cpu:
                break;
            case OrtProvider::cuda: {
                OrtCUDAProviderOptionsV2* raw=nullptr;
                const auto& api=Ort::GetApi();
                Ort::ThrowOnError(api.CreateCUDAProviderOptions(&raw));
                std::unique_ptr<OrtCUDAProviderOptionsV2,decltype(api.ReleaseCUDAProviderOptions)> provider(raw,api.ReleaseCUDAProviderOptions);
                auto id=std::to_string(config.device_id);
                const char* keys[]={"device_id","cudnn_conv_algo_search","arena_extend_strategy"};
                const char* vals[]={id.c_str(),"HEURISTIC","kSameAsRequested"};
                Ort::ThrowOnError(api.UpdateCUDAProviderOptions(provider.get(),keys,vals,3));
                options.AppendExecutionProvider_CUDA_V2(*provider);
                break;
            }
            case OrtProvider::openvino_gpu: {
#ifdef HOLOS_ENABLE_OPENVINO_GPU
                const auto& api = Ort::GetApi();
                OrtOpenVINOProviderOptions ov{};
                ov.device_type = config.openvino_device_type.c_str();
                ov.enable_opencl_throttling = 0;
                ov.enable_dynamic_shapes = openvino_dynamic_shapes_flag(config);
                Ort::ThrowOnError(api.SessionOptionsAppendExecutionProvider_OpenVINO(options, &ov));
#else
                throw RuntimeError("ort_openvino_gpu_disabled");
#endif
                break;
            }
            case OrtProvider::migraphx: {
#ifdef HOLOS_ENABLE_MIGRAPHX
                const auto& api = Ort::GetApi();
                OrtMIGraphXProviderOptions mgx{};
                mgx.device_id = config.device_id;
                mgx.migraphx_fp16_enable = config.enable_fp16 ? 1 : 0;
                mgx.migraphx_int8_enable = 0;
                Ort::ThrowOnError(api.SessionOptionsAppendExecutionProvider_MIGraphX(options, &mgx));
#else
                throw RuntimeError("ort_migraphx_disabled");
#endif
                break;
            }
        }
        for (const auto* name: {"encoder.onnx","prosody.onnx","source.onnx","decoder_window.onnx"}) {
            verify_holos_asset(assets,name,config.int8);
            sessions_.emplace_back(env_,(assets/name).c_str(),options);
        }
    }
    std::string_view backend_label() const noexcept override { return backend_; }
    std::string_view device_label() const noexcept override { return device_; }
    std::vector<Tensor> infer(Stage stage, const Inputs& inputs,
                              std::span<const std::string_view> outputs) override {
        try {
            auto& session=sessions_.at(static_cast<std::size_t>(stage));
            std::vector<std::string> in_names,out_names;
            std::vector<const char*> in_c,out_c;
            std::vector<Ort::Value> values;
            auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
            // ORT receives borrowed inputs for this synchronous Run only.
            for (const auto& [name,tensor]:inputs) {
                in_names.emplace_back(name);
                std::visit([&](const auto& xs) {
                    using T = typename std::remove_cvref_t<decltype(xs)>::value_type;
                    values.push_back(Ort::Value::CreateTensor<T>(mem,const_cast<T*>(xs.data()),xs.size(),
                                                               tensor.shape.data(),tensor.shape.size()));
                },tensor.values);
            }
            for (const auto& name:outputs) out_names.emplace_back(name);
            for (const auto& name:in_names) in_c.push_back(name.c_str());
            for (const auto& name:out_names) out_c.push_back(name.c_str());
            const auto reply=session.Run(Ort::RunOptions{nullptr},in_c.data(),values.data(),
                                         values.size(),out_c.data(),out_c.size());
            std::vector<Tensor> decoded;
            for (const auto& v:reply) {
                const auto info=v.GetTensorTypeAndShapeInfo();
                const auto shape=info.GetShape();
                const auto n=info.GetElementCount();
                if (n>1'000'000) throw RuntimeError("ort_unexpected_tensor_size");
                if (info.GetElementType()==ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                    const auto* p=v.GetTensorData<float>(); decoded.push_back({shape,F32(p,p+n)});
                } else if (info.GetElementType()==ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) {
                    const auto* p=v.GetTensorData<std::int64_t>(); decoded.push_back({shape,I64(p,p+n)});
                } else throw RuntimeError("ort_unexpected_type");
            }
            return decoded;
        } catch (const Ort::Exception&) {
            throw RuntimeError("ort_inference_failed");
        }
    }
};
}
std::unique_ptr<Runtime> open_ort_runtime(const std::filesystem::path& assets,
                                          const std::filesystem::path& lib,
                                          unsigned threads,
                                          const OrtProviderConfig& config) {
    validate_provider_config(config);
    bind_api(lib);
    try {
        return std::make_unique<OrtRuntime>(assets, threads, config);
    } catch (const RuntimeError&) {
        throw;
    } catch (const Ort::Exception&) {
        switch (config.provider) {
            case OrtProvider::cpu: throw RuntimeError("ort_model_setup_failed");
            case OrtProvider::cuda: throw RuntimeError("ort_cuda_setup_failed");
            case OrtProvider::openvino_gpu: throw RuntimeError("ort_openvino_gpu_setup_failed");
            case OrtProvider::migraphx: throw RuntimeError("ort_migraphx_setup_failed");
        }
        throw RuntimeError("ort_model_setup_failed");
    }
}
std::unique_ptr<Runtime> open_ort_cpu(const std::filesystem::path& assets,
                                    const std::filesystem::path& lib,unsigned threads,bool int8) {
    OrtProviderConfig config;
    config.provider = OrtProvider::cpu;
    config.int8 = int8;
    return open_ort_runtime(assets, lib, threads, config);
}
std::unique_ptr<Runtime> open_ort_cuda(const std::filesystem::path& assets,
                                     const std::filesystem::path& lib,unsigned threads,int device) {
    OrtProviderConfig config;
    config.provider = OrtProvider::cuda;
    config.device_id = device;
    return open_ort_runtime(assets, lib, threads, config);
}
}
