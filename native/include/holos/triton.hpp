#pragma once
#include "holos/runtime.hpp"
#include <memory>
#include <string>
#include <string_view>

namespace holos {

class TritonRuntime final : public Runtime {
public:
    explicit TritonRuntime(std::string base);
    ~TritonRuntime() override;
    void ready() const;
    void live() const;
    // Trusted internal monitoring only; do not forward to clients.
    std::string metrics(std::string_view base) const;
    std::vector<Tensor> infer(Stage stage,
                             const Inputs& inputs,
                             std::span<const std::string_view> outputs) override;

private:
    struct Impl;
    std::string base_;
    std::unique_ptr<Impl> impl_;
};
}
