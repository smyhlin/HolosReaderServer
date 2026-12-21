#pragma once
#include "holos/gateway.hpp"
#include <cstddef>
#include <filesystem>
#include <functional>
#include <vector>
namespace holos {
// Validate vocoder float output, notify on_rendered_count once before the first
// PCM chunk when count > 0 and all samples are finite, then stream PCM16 chunks.
EngineResult emit_supertonic_float_pcm(const float* samples, std::size_t count, PcmSink& sink,
                                       const std::function<void(std::size_t)>& on_rendered_count = {});
std::shared_ptr<Engine> open_supertonic(const std::filesystem::path& assets,
                                       const std::filesystem::path& library,
                                       unsigned threads, std::string voice);
std::vector<std::shared_ptr<Engine>> open_supertonic_presets(const std::filesystem::path& assets,
                                                           const std::filesystem::path& library,
                                                           unsigned threads);
}
