#pragma once
#include "holos/ort_provider.hpp"
#include "holos/runtime.hpp"
#include <filesystem>
#include <memory>
namespace holos {
std::unique_ptr<Runtime> open_ort_cpu(const std::filesystem::path& assets,
                                     const std::filesystem::path& library,
                                     unsigned threads);
// CUDA is used only by the staged custom Triton backend, never silently.
std::unique_ptr<Runtime> open_ort_cuda(const std::filesystem::path& assets,
                                      const std::filesystem::path& library,
                                      unsigned threads, int device_id);
}
