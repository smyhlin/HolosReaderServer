#pragma once
#include "holos/runtime.hpp"
#include <filesystem>
#include <functional>
#include <memory>
namespace holos {
enum class HolosPreset { speaker84, speaker43 };
class SpeechModel {
public:
    using Cancel = std::function<bool()>;
    using FloatEmit = std::function<bool(std::span<const float>)>;
    using Emit = std::function<bool(std::span<const std::int16_t>)>;
    SpeechModel(const std::filesystem::path& assets,std::unique_ptr<Runtime> runtime,
                bool fixed_width,bool use_stress,bool load_adaptive=false);
    ~SpeechModel();
    SpeechModel(const SpeechModel&)=delete;
    void render(std::string_view text,float speed,const Cancel&,const Emit&,bool prepared=false,
                HolosPreset preset=HolosPreset::speaker84);
    void render_float(std::string_view text,float speed,const Cancel&,const FloatEmit&,bool prepared,
                      HolosPreset preset=HolosPreset::speaker84);
private:
    struct State;
    std::unique_ptr<State> state_;
};
}
