#pragma once
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
namespace holos {
enum class Stage { encoder, prosody, source, decoder };
using F32 = std::vector<float>;
using I64 = std::vector<std::int64_t>;
struct Tensor { I64 shape; std::variant<F32,I64> values; };
using Inputs = std::vector<std::pair<std::string_view,Tensor>>;
class RuntimeError : public std::runtime_error {
public:
    explicit RuntimeError(const char* stable_code) : std::runtime_error(stable_code) {}
};
class Runtime {
public:
    virtual ~Runtime() = default;
    virtual std::string_view backend_label() const noexcept { return "ort-cpu"; }
    virtual std::string_view device_label() const noexcept { return "cpu"; }
    virtual std::vector<Tensor> infer(Stage, const Inputs&, std::span<const std::string_view>) = 0;
};
} // namespace holos
