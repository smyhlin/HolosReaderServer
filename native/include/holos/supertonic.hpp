#pragma once
#include "holos/gateway.hpp"
#include <filesystem>
#include <vector>
namespace holos {
std::shared_ptr<Engine> open_supertonic(const std::filesystem::path& assets,
                                       const std::filesystem::path& library,
                                       unsigned threads, std::string voice);
std::vector<std::shared_ptr<Engine>> open_supertonic_presets(const std::filesystem::path& assets,
                                                           const std::filesystem::path& library,
                                                           unsigned threads);
}
