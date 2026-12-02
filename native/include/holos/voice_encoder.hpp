#pragma once

#include "holos/runtime.hpp"

#include <filesystem>
#include <memory>

namespace holos {

inline constexpr std::size_t voice_embedding_size = 256;
inline constexpr unsigned voice_reference_rate = 24'000;
inline constexpr unsigned voice_reference_min_rate = 8'000;
inline constexpr unsigned voice_reference_max_rate = 96'000;
inline constexpr unsigned voice_reference_min_seconds = 1;
inline constexpr unsigned voice_reference_max_seconds = 15;
inline constexpr std::size_t voice_reference_max_bytes = 3 * 1024 * 1024;

class InvalidVoiceReference : public RuntimeError {
public:
    explicit InvalidVoiceReference(const char* code) : RuntimeError(code) {}
};

// Read one bounded RIFF PCM16 mono WAV and return samples at the encoder rate.
F32 decode_voice_reference(std::string_view wav);

class SpeakerEmbedding {
public:
    // Rehydration takes the exact stored recipe vector without renormalizing it.
    explicit SpeakerEmbedding(std::span<const float> normalized);
    // Preset auditioning preserves the exact catalog vector magnitude (finite, non-zero).
    static SpeakerEmbedding from_preset_vector(std::span<const float> values);
    std::span<const float> values() const noexcept { return std::get<F32>(tensor_.values); }
private:
    SpeakerEmbedding() = default;
private:
    friend class SpeechModel;
    Tensor tensor_;
};

class VoiceEncoder {
public:
    // The directory must contain the verified Reader release voice_encoder.onnx.
    VoiceEncoder(const std::filesystem::path& assets, const std::filesystem::path& ort);
    ~VoiceEncoder();
    VoiceEncoder(const VoiceEncoder&) = delete;
    VoiceEncoder& operator=(const VoiceEncoder&) = delete;

    SpeakerEmbedding extract(std::string_view wav);
private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace holos
