#pragma once
#include "holos/runtime.hpp"
#include <filesystem>
#include <functional>
#include <memory>
namespace holos {
class SpeakerEmbedding;
enum class HolosPreset : int { speaker84=84, speaker43=43, haska=100 };
std::span<const HolosPreset> holos_presets();
class SpeechModel {
public:
    using Cancel = std::function<bool()>;
    using FloatEmit = std::function<bool(std::span<const float>)>;
    using Emit = std::function<bool(std::span<const std::int16_t>)>;
    // Exact synthesized speech-span boundary callback in 24 kHz presentation frames
    // (excluding inter-span implicit silence pauses) and input UTF-16 code units.
    using SpanEmit = std::function<void(std::size_t utf16_start, std::size_t utf16_end,
                                        std::uint64_t start_frame, std::uint64_t end_frame)>;
    SpeechModel(const std::filesystem::path& assets,std::unique_ptr<Runtime> runtime,
                bool fixed_width,bool use_stress,bool load_adaptive=false,bool load_all=false,bool int8=false);
    ~SpeechModel();
    SpeechModel(const SpeechModel&)=delete;
    void render(std::string_view text,float speed,const Cancel&,const Emit&,bool prepared=false,
                HolosPreset preset=HolosPreset::speaker84, const SpeakerEmbedding* speaker=nullptr,
                const SpanEmit& span_emit={});
    // Prepared-block research uses explicit sentence pauses instead of generic span silence.
    void render_prepared_no_implicit_pause(std::string_view,float,const Cancel&,const Emit&,HolosPreset);
    void render_float(std::string_view text,float speed,const Cancel&,const FloatEmit&,bool prepared,
                      HolosPreset preset=HolosPreset::speaker84, const SpeakerEmbedding* speaker=nullptr,
                      const SpanEmit& span_emit={});
private:
    void render_float_impl(std::string_view,float,const Cancel&,const FloatEmit&,bool,HolosPreset,bool,
                           const SpeakerEmbedding*,const SpanEmit&);
    struct State;
    std::unique_ptr<State> state_;
};
}
