#include "holos/triton.hpp"
#include <array>
#include <cmath>
#include <iostream>

int main(int argc, char** argv) {
    using namespace holos;
    if (argc != 3) return 2;
    try {
        const std::string_view mode(argv[2]);
        const bool gpu = mode == "gpu" || mode == "batch" || mode == "bad_alignment";
        TritonRuntime triton(argv[1], gpu, gpu ? 4 : 1, gpu ? 4 : 1);
        if (mode == "gpu") {
            triton.ready();
            return 0;
        }
        if (mode == "batch" || mode == "bad_alignment") {
            F32 features(512 * 3);
            for (std::size_t i = 0; i < features.size(); ++i) features[i] = static_cast<float>(i);
            const Tensor tokens{{1,512,3}, std::move(features)};
            const Tensor voice_a{{1,256}, F32(256, 17.f)}, voice_b{{1,256}, F32(256, 18.f)};
            const I64 a{2,0}, b{1, mode == "bad_alignment" ? 3 : 2};
            const F32 f0_a(4,1.f), f0_b(4,2.f), e_a(4,3.f), e_b(4,4.f);
            const F32 source_a(1200,5.f), source_b(1200,6.f);
            const std::array<DecoderWindow,2> windows{{
                {tokens,a,f0_a,e_a,source_a,voice_a},
                {tokens,b,f0_b,e_b,source_b,voice_b},
            }};
            const auto out = triton.decode_windows(windows);
            return (out.size() == 2 && out[0].shape == I64{1,1200} && out[1].shape == I64{1,1200} &&
                std::get<F32>(out[0].values) == F32(1200,0.25f) &&
                std::get<F32>(out[1].values) == F32(1200,0.5f)) ? 0 : 5;
        }
        if (mode == "health") {
            triton.live();
            triton.ready();
            return triton.metrics(argv[1]) == "test_metric 1\n" ? 0 : 3;
        }
        const Inputs inputs = {{"tokens", Tensor{{1, 2}, I64{3, 4}}},
                               {"speed", Tensor{{1}, F32{1.25f}}}};
        const std::array<std::string_view,2> names{"acoustic_tokens", "durations"};
        const auto out = triton.infer(Stage::encoder, inputs, names);
        return (out.size() == 2 && out[0].shape == I64{1, 1} && out[1].shape == I64{1, 1} &&
            std::get<F32>(out[0].values) == F32{0.5f} && std::get<I64>(out[1].values) == I64{5}) ? 0 : 4;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
