#pragma once
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
namespace holos {
enum class Stage { encoder, prosody, source, decoder };
using F32 = std::vector<float>;
using I64 = std::vector<std::int64_t>;
struct Tensor { I64 shape; std::variant<F32,I64> values; };
using Inputs = std::vector<std::pair<std::string_view,Tensor>>;
struct DecoderWindow {
    const Tensor& acoustic_tokens;
    std::span<const std::int64_t> frame_to_token;
    std::span<const float> f0;
    std::span<const float> energy;
    std::span<const float> source;
    const Tensor& voice;
};
class RuntimeError : public std::runtime_error {
public:
    explicit RuntimeError(const char* stable_code) : std::runtime_error(stable_code) {}
};
class Runtime {
public:
    virtual ~Runtime() = default;
    virtual std::string_view backend_label() const noexcept { return "ort-cpu"; }
    virtual std::string_view device_label() const noexcept { return "cpu"; }
    virtual std::vector<Tensor> infer(Stage, const Inputs&, std::span<const std::string_view>) = 0;
    virtual unsigned decoder_window_limit() const noexcept { return 1; }
    virtual std::vector<Tensor> decode_windows(std::span<const DecoderWindow> windows);
};
inline std::vector<Tensor> Runtime::decode_windows(std::span<const DecoderWindow> windows) {
    constexpr std::string_view names[]{"audio"};
    std::vector<Tensor> result;
    result.reserve(windows.size());
    for (const auto& window : windows) {
        const auto frames=static_cast<std::int64_t>(window.frame_to_token.size());
        auto output=infer(Stage::decoder,
            {{"acoustic_tokens",window.acoustic_tokens},
             {"frame_to_token",{{frames},I64(window.frame_to_token.begin(),window.frame_to_token.end())}},
             {"f0",{{1,frames*2},F32(window.f0.begin(),window.f0.end())}},
             {"energy",{{1,frames*2},F32(window.energy.begin(),window.energy.end())}},
             {"source",{{1,frames*600},F32(window.source.begin(),window.source.end())}},
             {"voice",window.voice}},names);
        if(output.size()!=1) throw RuntimeError("missing_model_output");
        result.push_back(std::move(output.front()));
    }
    return result;
}
} // namespace holos
