#include "holos/triton.hpp"
#include <array>
#include <cmath>
#include <iostream>

int main(int argc, char** argv) {
    using namespace holos;
    if (argc != 3) return 2;
    try {
        TritonRuntime triton(argv[1]);
        const std::string_view mode(argv[2]);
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
