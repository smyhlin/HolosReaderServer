#pragma once
#include "holos/gateway.hpp"
#include <filesystem>
namespace holos {
std::shared_ptr<Engine> open_supertonic(const std::filesystem::path& assets,
                                       const std::filesystem::path& library,
                                       unsigned threads, std::string voice);
}
