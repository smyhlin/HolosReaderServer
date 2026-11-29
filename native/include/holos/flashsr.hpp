#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace holos {
class FlashSr {
public:
    using Cancel = std::function<bool()>;
    static constexpr int input_rate=24000, output_rate=48000;
    FlashSr(const std::filesystem::path& assets,const std::filesystem::path& lib);
    ~FlashSr();
    FlashSr(const FlashSr&)=delete;
    // One duration-preserving window. Eligible graph failure throws, never
    // returns a dry result. True silence/low-signal is a declared DSP case.
    std::vector<float> enhance(std::span<const float>,const Cancel&);
private:
    struct State;
    std::unique_ptr<State> state_;
};

class FlashSrPcmStream {
public:
    using Emit = std::function<bool(std::span<const std::int16_t>)>;
    FlashSrPcmStream(FlashSr&,FlashSr::Cancel,Emit);
    bool push(std::span<const float>);
    bool finish();
private:
    bool emit(std::size_t);
    FlashSr& engine_;
    FlashSr::Cancel cancelled_;
    Emit output_;
    std::vector<float> pending_, previous_;
    bool failed_ = false;
};
}
