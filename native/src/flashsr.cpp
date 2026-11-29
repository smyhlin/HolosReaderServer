// Native port of the Reader's FlashSrOnnx and FlashSrPcmStream DSP.
#include "holos/flashsr.hpp"
#include "holos/assets.hpp"
#include "holos/runtime.hpp"
#include "ort_api.hpp"

#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <numeric>

namespace holos {
namespace {
constexpr int model_rate=16000, source_rate=FlashSr::input_rate, target_rate=FlashSr::output_rate;
constexpr std::size_t window=source_rate, context=source_rate*32/1000;
constexpr int model_context=512, minimum_signal_frames=320;
constexpr float threshold=0.0005f;
constexpr float mix=0.25f;
constexpr double pi=std::numbers::pi_v<double>;

std::vector<float> linear(std::span<const float> input,int from,int to) {
    if (input.empty()) return {};
    const auto n=std::max<std::size_t>(1,input.size()*to/from);
    const double ratio=static_cast<double>(from)/to;
    std::vector<float> output(n);
    for (std::size_t i=0;i<n;++i) {
        double pos=i*ratio;
        const auto a=std::min(static_cast<std::size_t>(pos),input.size()-1);
        const auto b=std::min(a+1,input.size()-1);
        const auto frac=static_cast<float>(pos-a);
        output[i]=input[a]*(1.f-frac)+input[b]*frac;
    }
    return output;
}

std::vector<float> for_model(std::span<const float> input) {
    constexpr int radius=32;
    static const auto taps=[] {
        std::array<double,2*radius+1> result{};
        constexpr double cutoff=0.45*model_rate/source_rate;
        for (int i=-radius;i<=radius;++i) {
            const auto sinc=i==0 ? 2*cutoff : std::sin(2*pi*cutoff*i)/(pi*i);
            result[i+radius]=sinc*(0.5+0.5*std::cos(pi*i/radius));
        }
        const auto total=std::accumulate(result.begin(),result.end(),0.);
        for (auto& v:result) v/=total;
        return result;
    }();
    std::vector<float> low(input.size());
    for (std::size_t i=0;i<input.size();++i) {
        double sum=0;
        for (int tap=-radius;tap<=radius;++tap)
            sum+=input[std::clamp<int>(static_cast<int>(i)+tap,0,static_cast<int>(input.size()-1))]*taps[tap+radius];
        low[i]=static_cast<float>(sum);
    }
    return linear(low,source_rate,model_rate);
}

void match_level(std::span<float> wet,std::span<const float> dry) {
    const float alpha=static_cast<float>(std::exp(-2*pi*25/target_rate));
    float last_in=wet.front(), last_out=0, peak=0;
    double sum=0, reference=0;
    for (auto& current:wet) {
        if (!std::isfinite(current) || std::abs(current)>2)
            throw RuntimeError("flashsr_invalid_samples");
        const float next=alpha*(last_out+current-last_in);
        last_in=current;
        last_out=next;
        current=next;
        peak=std::max(peak,std::abs(next));
        sum+=static_cast<double>(next)*next;
    }
    for (auto d:dry) reference+=static_cast<double>(d)*d;
    const auto target=std::sqrt(reference/dry.size()), actual=std::sqrt(sum/wet.size());
    if (actual<1e-5 || target<1e-5) throw RuntimeError("flashsr_invalid_level");
    const auto gain=static_cast<float>(std::min({target/actual,0.98/peak,2.0}));
    for (auto& value:wet) value*=gain;
}
}

struct FlashSr::State {
    Ort::Env env{ORT_LOGGING_LEVEL_FATAL,"holos-flashsr"};
    Ort::Session session{nullptr};
    explicit State(const std::filesystem::path& asset) {
        env.DisableTelemetryEvents();
        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(1);
        options.SetInterOpNumThreads(1);
        options.AddConfigEntry("session.intra_op.allow_spinning","0");
        session=Ort::Session(env,asset.c_str(),options);
    }
};

FlashSr::FlashSr(const std::filesystem::path& assets,const std::filesystem::path& lib) {
    bind_api(lib);
    verify_asset(assets,"flashsr.onnx");
    try { state_=std::make_unique<State>(assets/"flashsr.onnx"); }
    catch (const Ort::Exception&) { throw RuntimeError("flashsr_model_setup_failed"); }
}
FlashSr::~FlashSr()=default;

std::vector<float> FlashSr::enhance(std::span<const float> input,const Cancel& cancelled) {
    if (input.empty() || cancelled()) return {};
    if (input.size()>window+2*context) throw RuntimeError("flashsr_window_too_large");
    if (std::any_of(input.begin(),input.end(),[](float v){return !std::isfinite(v);}))
        throw RuntimeError("flashsr_invalid_input");
    auto dry=linear(input,source_rate,target_rate);
    auto input16=for_model(input);
    if (cancelled()) return {};
    // Silence cannot yield a usable modeled signal. This pre-inference
    // definition is not used for failed/invalid graph output. Pad short speech.
    if (std::none_of(input16.begin(),input16.end(),[](float v){return std::abs(v)>=threshold;}))
        return dry;
    const auto frames=std::max<std::size_t>(minimum_signal_frames,input16.size());
    std::vector<float> extended(frames+2*model_context);
    std::copy(input16.begin(),input16.end(),extended.begin()+model_context);
    std::vector<float> wet;
    try {
        auto mem=Ort::MemoryInfo::CreateCpu(OrtArenaAllocator,OrtMemTypeDefault);
        const int64_t shape[]={1,static_cast<int64_t>(extended.size())};
        auto tensor=Ort::Value::CreateTensor<float>(mem,extended.data(),extended.size(),shape,2);
        const char* in="audio_values";
        const char* out="reconstruction";
        auto values=state_->session.Run(Ort::RunOptions{nullptr},&in,&tensor,1,&out,1);
        if (cancelled()) return {};
        const auto info=values[0].GetTensorTypeAndShapeInfo();
        if (info.GetElementType()!=ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
            info.GetShape()!=std::vector<int64_t>{1,3*shape[1]})
            throw RuntimeError("flashsr_invalid_output");
        const auto* all=values[0].GetTensorData<float>();
        const auto* start=all+3*model_context;
        wet.assign(start,start+3*input16.size());
    } catch (const Ort::Exception&) { throw RuntimeError("flashsr_inference_failed"); }
    match_level(wet,dry);
    for (std::size_t i=0;i<dry.size();++i)
        dry[i]+=mix*(wet[std::min(i,wet.size()-1)]-dry[i]);
    return dry;
}

FlashSrPcmStream::FlashSrPcmStream(FlashSr& engine,FlashSr::Cancel cancelled,Emit output)
    :engine_(engine),cancelled_(std::move(cancelled)),output_(std::move(output)) {
    pending_.reserve(window+context);
    previous_.reserve(context);
}

bool FlashSrPcmStream::push(std::span<const float> samples) {
    while (!samples.empty()) {
        if (failed_ || cancelled_()) return false;
        const auto count=std::min(samples.size(),window+context-pending_.size());
        pending_.insert(pending_.end(),samples.begin(),samples.begin()+count);
        samples=samples.subspan(count);
        if (pending_.size()==window+context) {
            if (!emit(window)) return false;
            previous_.assign(pending_.begin()+window-context,pending_.begin()+window);
            pending_.erase(pending_.begin(),pending_.begin()+window);
        }
    }
    return true;
}

bool FlashSrPcmStream::finish() {
    if (failed_ || cancelled_()) return false;
    if (!pending_.empty() && !emit(pending_.size())) return false;
    pending_.clear();
    return true;
}

bool FlashSrPcmStream::emit(std::size_t frames) {
    std::vector<float> extended=previous_;
    extended.insert(extended.end(),pending_.begin(),pending_.end());
    auto wet=engine_.enhance(extended,cancelled_);
    if (cancelled_()) return false;
    if (wet.size()!=2*extended.size()) throw RuntimeError("flashsr_invalid_duration");
    const auto dry=linear(extended,source_rate,target_rate);
    const auto offset=2*previous_.size();
    const auto n=2*frames;
    const auto edge=std::max<std::size_t>(1,std::min<std::size_t>(n/2,target_rate*8/1000));
    std::vector<std::int16_t> output(n);
    for (std::size_t i=0;i<n;++i) {
        const float weight=static_cast<float>(std::min({i,n-1-i,edge}))/edge;
        const auto sample=dry[offset+i]+weight*(wet[offset+i]-dry[offset+i]);
        output[i]=static_cast<std::int16_t>(std::nearbyint(32767.f*std::clamp(sample,-1.f,1.f)));
    }
    if (!output_(output)) { failed_=true; return false; }
    return true;
}
}
