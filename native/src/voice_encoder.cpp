#include "holos/voice_encoder.hpp"

#include "holos/assets.hpp"
#include "ort_api.hpp"

#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <mutex>

namespace holos {
namespace {

std::uint16_t le16(std::string_view bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset]) |
        (static_cast<unsigned>(static_cast<unsigned char>(bytes[offset + 1])) << 8));
}

std::uint32_t le32(std::string_view bytes, std::size_t offset) {
    return le16(bytes, offset) | (static_cast<std::uint32_t>(le16(bytes, offset + 2)) << 16);
}

double squared_norm(std::span<const float> values) {
    double sum = 0;
    for (float value : values) {
        if (!std::isfinite(value)) throw RuntimeError("invalid_voice_embedding");
        sum += static_cast<double>(value) * value;
    }
    return sum;
}

} // namespace

F32 decode_voice_reference(std::string_view wav) {
    if (wav.size() > voice_reference_max_bytes) throw InvalidVoiceReference("voice_clip_too_large");
    if (wav.size() < 12 || wav.substr(0, 4) != "RIFF" || wav.substr(8, 4) != "WAVE" ||
        le32(wav, 4) != wav.size() - 8) throw InvalidVoiceReference("invalid_voice_wav");
    unsigned rate = 0;
    std::string_view pcm;
    for (std::size_t offset = 12; offset < wav.size();) {
        if (wav.size() - offset < 8) throw InvalidVoiceReference("invalid_voice_wav");
        const auto kind = wav.substr(offset, 4);
        const std::size_t bytes = le32(wav, offset + 4);
        const auto start = offset + 8;
        if (bytes > wav.size() - start || (bytes % 2 && bytes == wav.size() - start))
            throw InvalidVoiceReference("invalid_voice_wav");
        if (kind == "fmt ") {
            if (rate || bytes < 16 || (bytes != 16 && (bytes < 18 || le16(wav, start + 16) != bytes - 18)))
                throw InvalidVoiceReference("invalid_voice_wav");
            rate = le32(wav, start + 4);
            if (le16(wav, start) != 1 || le16(wav, start + 2) != 1 || le16(wav, start + 14) != 16 ||
                rate < voice_reference_min_rate || rate > voice_reference_max_rate)
                throw InvalidVoiceReference("unsupported_voice_wav");
            if (le16(wav, start + 12) != 2 || le32(wav, start + 8) != rate * 2)
                throw InvalidVoiceReference("invalid_voice_wav");
        } else if (kind == "data") {
            if (!rate || !pcm.empty() || !bytes || bytes % 2)
                throw InvalidVoiceReference("invalid_voice_wav");
            pcm = wav.substr(start, bytes);
        }
        offset = start + bytes + bytes % 2;
    }
    if (pcm.empty()) throw InvalidVoiceReference("invalid_voice_wav");
    const auto frames = pcm.size() / 2;
    if (frames < rate * voice_reference_min_seconds || frames > rate * voice_reference_max_seconds)
        throw InvalidVoiceReference("voice_clip_duration");

    const auto sample = [&](std::size_t index) {
        return std::bit_cast<std::int16_t>(le16(pcm, index * 2)) / 32768.f;
    };
    const auto output_frames = static_cast<std::uint64_t>(frames) * voice_reference_rate / rate;
    F32 audio(output_frames);
    const double ratio = static_cast<double>(rate) / voice_reference_rate;
    for (std::size_t i = 0; i < audio.size(); ++i) {
        const double position = i * ratio;
        const auto left = static_cast<std::size_t>(position);
        const auto right = std::min(left + 1, frames - 1);
        const auto fraction = static_cast<float>(position - left);
        audio[i] = sample(left) * (1.f - fraction) + sample(right) * fraction;
    }
    return audio;
}

SpeakerEmbedding::SpeakerEmbedding(std::span<const float> normalized) {
    if (normalized.size() != voice_embedding_size || std::abs(squared_norm(normalized) - 1.) > 1e-4)
        throw RuntimeError("invalid_voice_embedding");
    tensor_ = Tensor{{1, voice_embedding_size}, F32(normalized.begin(), normalized.end())};
}

SpeakerEmbedding SpeakerEmbedding::from_preset_vector(std::span<const float> values) {
    if (values.size() != voice_embedding_size) throw RuntimeError("invalid_voice_embedding");
    const double sq = squared_norm(values);
    if (!(sq > 1e-12 && std::isfinite(sq))) throw RuntimeError("invalid_voice_embedding");
    SpeakerEmbedding embedding;
    embedding.tensor_ = Tensor{{1, voice_embedding_size}, F32(values.begin(), values.end())};
    return embedding;
}

struct VoiceEncoder::State {
    Ort::Env env{ORT_LOGGING_LEVEL_FATAL, "holos-voice-encoder"};
    Ort::Session session{nullptr};
    std::mutex inference;
    explicit State(const std::filesystem::path& graph) {
        env.DisableTelemetryEvents();
        Ort::SessionOptions options;
        options.SetIntraOpNumThreads(1);
        options.SetInterOpNumThreads(1);
        options.AddConfigEntry("session.intra_op.allow_spinning", "0");
        session = Ort::Session(env, graph.c_str(), options);
    }
};

VoiceEncoder::VoiceEncoder(const std::filesystem::path& assets, const std::filesystem::path& ort) {
    constexpr auto graph = "voice_encoder.onnx";
    verify_asset(assets, graph);
    bind_api(ort);
    try {
        state_ = std::make_unique<State>(assets / graph);
    } catch (const Ort::Exception&) {
        throw RuntimeError("voice_encoder_setup_failed");
    }
}

VoiceEncoder::~VoiceEncoder() = default;

SpeakerEmbedding VoiceEncoder::extract(std::string_view wav) {
    auto audio = decode_voice_reference(wav);
    std::unique_lock lock(state_->inference, std::try_to_lock);
    if (!lock.owns_lock()) throw RuntimeError("voice_encoder_busy");
    try {
        constexpr const char* input_name = "audio";
        constexpr const char* output_name = "style";
        const std::array<std::int64_t, 2> shape{1, static_cast<std::int64_t>(audio.size())};
        auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        auto input = Ort::Value::CreateTensor<float>(memory, audio.data(), audio.size(), shape.data(), shape.size());
        auto result = state_->session.Run(Ort::RunOptions{nullptr}, &input_name, &input, 1, &output_name, 1);
        const auto info = result.front().GetTensorTypeAndShapeInfo();
        if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || info.GetShape() != I64{1, voice_embedding_size})
            throw RuntimeError("invalid_voice_embedding");
        const std::span samples(result.front().GetTensorData<float>(), voice_embedding_size);
        const auto norm = static_cast<float>(std::sqrt(squared_norm(samples)));
        if (!(norm > 1e-6f && std::isfinite(norm))) throw RuntimeError("invalid_voice_embedding");
        std::array<float, voice_embedding_size> normalized;
        std::transform(samples.begin(), samples.end(), normalized.begin(), [&](float value) { return value / norm; });
        return SpeakerEmbedding(normalized);
    } catch (const Ort::Exception&) {
        throw RuntimeError("voice_encoder_inference_failed");
    }
}

} // namespace holos
