#include "holos/triton.hpp"
#include <array>
#include <cmath>
#include <fstream>
#include <iostream>
#include <numeric>

int main(int argc, char** argv) {
    using namespace holos;
    if (argc != 3) return 2;
    try {
        TritonRuntime runtime(argv[1]);
        runtime.ready();
        F32 voice(256);
        std::ifstream voice_file(argv[2], std::ios::binary);
        if (!voice_file.read(reinterpret_cast<char*>(voice.data()), sizeof(float) * 256)) return 3;
        const Tensor v{{1,256},voice};
        const I64 tokens{0, 60, 75, 80, 21, 45, 25, 71, 0};
        const auto tok_size = static_cast<std::int64_t>(tokens.size());
        auto enc = runtime.infer(Stage::encoder, {{"tokens", {{1,tok_size},tokens}}, {"voice", v},
                                  {"speed",{{1},F32{1.f}}}},
                                  std::array<std::string_view,3>{"acoustic_tokens","prosodic_tokens","durations"});
        if(enc[0].shape!=I64{1,512,tok_size} || enc[1].shape!=I64{1,tok_size,512} || enc[2].shape!=I64{1,tok_size})
            return 4;
        I64 gather;
        auto durations=std::get<I64>(enc[2].values);
        for(std::size_t i=0;i<durations.size();++i) {
            auto n=durations[i]; if(n<0 || n>1000 || gather.size()+n>1000) return 5;
            gather.insert(gather.end(),n,i);
        }
        const auto frames=static_cast<std::int64_t>(gather.size());
        if(frames<1) return 6;
        auto pro = runtime.infer(Stage::prosody,{{"prosodic_tokens",std::move(enc[1])},
                                 {"frame_to_token",{{frames},gather}},{"voice",v}},
                                 std::array<std::string_view,2>{"f0","energy"});
        if(pro[0].shape != I64{1,frames*2} || pro[1].shape != I64{1,frames*2}) return 7;
        auto src = runtime.infer(Stage::source,{{"f0",pro[0]}},std::array<std::string_view,1>{"source"});
        if(src[0].shape != I64{1,frames*600}) return 8;
        auto window=std::min<std::int64_t>(frames,80);
        gather.resize(window);
        for(auto& x:pro) {
            x.shape={1,window*2}; std::get<F32>(x.values).resize(window*2);
        }
        src[0].shape={1,window*600}; std::get<F32>(src[0].values).resize(window*600);
        auto dec = runtime.infer(Stage::decoder,{{"acoustic_tokens",std::move(enc[0])},
                                 {"frame_to_token",{{window},gather}},{"f0",std::move(pro[0])},
                                 {"energy",std::move(pro[1])},{"source",std::move(src[0])},{"voice",v}},
                                 std::array<std::string_view,1>{"audio"});
        if(dec[0].shape != I64{1,window*600}) return 9;
        double energy=0.;
        for(auto f:std::get<F32>(dec[0].values)) {
            if (!std::isfinite(f)) return 10;
            energy+=f*f;
        }
        if(energy<0.001) return 11;
        std::cout<<"Four real ONNX CPU stages via simulated Triton wire: "<<window*600
                 <<" finite samples, decoder RMS="<<std::sqrt(energy/(window*600))<<'\n';
    } catch (const std::exception& err) {
        std::cerr<<err.what()<<'\n'; return 1;
    }
}
