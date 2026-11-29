#pragma once
#include <filesystem>
#include <string_view>
#include <vector>
namespace holos {
void verify_asset(const std::filesystem::path&, std::string_view name);
std::vector<unsigned char> checked_asset(const std::filesystem::path&, std::string_view name);
}
