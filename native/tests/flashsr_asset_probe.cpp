#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#include <cmath>
#include <cstdint>
#include <dlfcn.h>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>
int main(int argc,char** argv) {
    if (argc!=3) return 2;
    using GetApi=const OrtApiBase*(*)();
    auto* lib=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
    if (!lib) throw std::runtime_error("runtime");
    const auto bind=reinterpret_cast<GetApi>(dlsym(lib,"OrtGetApiBase"));
    if (!bind) throw std::runtime_error("api");
    const auto* api=bind()->GetApi(ORT_API_VERSION);
    if (!api) throw std::runtime_error("abi");
    Ort::InitApi(api);
    Ort::Env env(ORT_LOGGING_LEVEL_WARNING,"holos-flashsr-probe");
    env.DisableTelemetryEvents();
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(1);
    options.SetInterOpNumThreads(1);
    Ort::Session session(env,argv[2],options);
    auto mem=Ort::MemoryInfo::CreateCpu(OrtArenaAllocator,OrtMemTypeDefault);
    const char* input_name="audio_values";
    const char* output_name="reconstruction";
    for (int n:{3200,10240}) {
        std::vector<float> synthetic(n);
        for (int i=0;i<n;++i) synthetic[i]=0.15f*std::sin(2.0*3.141592653589793*440*i/16000);
        int64_t shape[2]={1,n};
        auto tensor=Ort::Value::CreateTensor<float>(mem,synthetic.data(),synthetic.size(),shape,2);
        auto values=session.Run(Ort::RunOptions{nullptr},&input_name,&tensor,1,&output_name,1);
        const auto info=values[0].GetTensorTypeAndShapeInfo();
        if (info.GetElementType()!=ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
            info.GetShape()!=std::vector<int64_t>{1,3*n}) throw std::runtime_error("output shape");
        const auto* pcm=values[0].GetTensorData<float>();
        double energy=0;
        for (int i=0;i<3*n;++i) {
            if (!std::isfinite(pcm[i])) throw std::runtime_error("nonfinite output");
            energy+=static_cast<double>(pcm[i])*pcm[i];
        }
        if (!(energy>0)) throw std::runtime_error("silent output");
        std::cout<<"FlashSR pinned C++ ORT CPU ABI "<<ORT_API_VERSION<<": "<<n<<" @16k -> "<<3*n<<" @48k, finite non-silent FP32 output\n";
    }
}
