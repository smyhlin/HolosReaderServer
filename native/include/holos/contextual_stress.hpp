#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace holos {
inline constexpr std::string_view contextual_profile = "uk-contextual-stress-fp32-v1";
inline constexpr std::size_t contextual_max_request = 64 * 1024;

struct ContextualBusy : std::runtime_error { using std::runtime_error::runtime_error; };
struct ContextualPayload : std::runtime_error { using std::runtime_error::runtime_error; };

class ContextualStress {
public:
    ContextualStress(const std::filesystem::path& manifest, const std::filesystem::path& ort);
    ~ContextualStress();
    std::string_view recipe() const noexcept;
    std::string resolve(std::string_view request, const std::function<bool()>& cancelled);
private:
    struct State;
    std::unique_ptr<State> state_;
};
}
