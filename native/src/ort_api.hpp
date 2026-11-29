#pragma once
#include <filesystem>

namespace holos {
// Process-wide API table used by all native ORT graph adapters.
void bind_api(const std::filesystem::path& lib);
}
