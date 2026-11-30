#pragma once
#include "holos/runtime.hpp"
#include <memory>
#include <string>
#include <string_view>

namespace holos {

class TritonRuntime final : public Runtime {
public:
    explicit TritonRuntime(std::string base, bool require_gpu = false,
                           unsigned model_batch = 1, unsigned window_batch = 1);
    ~TritonRuntime() override;
    void ready() const;
    void live() const;
    // Trusted internal monitoring only; do not forward to clients.
    std::string metrics(std::string_view base) const;
    std::vector<Tensor> infer(Stage stage,
                             const Inputs& inputs,
                             std::span<const std::string_view> outputs) override;

    unsigned decoder_window_limit() const noexcept override { return window_batch_; }
    std::vector<Tensor> decode_windows(std::span<const DecoderWindow> windows) override;

private:
    std::vector<Tensor> request(std::string_view worker, const Inputs& inputs,
                                std::span<const std::string_view> outputs);
    struct Impl;
    std::string base_;
    bool require_gpu_;
    unsigned model_batch_;
    unsigned window_batch_;
    std::unique_ptr<Impl> impl_;
};
}
