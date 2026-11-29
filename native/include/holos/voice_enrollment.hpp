#pragma once

#include "holos/voice_encoder.hpp"

#include <functional>
#include <string>

namespace holos {

struct PrivateVoice {
    std::string id;
    std::shared_ptr<const SpeakerEmbedding> speaker;
    std::string recipe;
};

class VoiceEnrollmentError : public RuntimeError {
public:
    VoiceEnrollmentError(int status, const char* code) : RuntimeError(code), status(status) {}
    const int status;
};

// One installation is one owner. The caller authenticates the owner's bearer token.
class VoiceEnrollment {
public:
    using Cancel = std::function<bool()>;
    VoiceEnrollment(const std::filesystem::path& directory, const std::filesystem::path& model,
                    const std::filesystem::path& ort);
    ~VoiceEnrollment();
    std::vector<PrivateVoice> list() const;
    PrivateVoice enroll(std::string_view key, std::string_view fingerprint, std::string_view wav, const Cancel& cancelled);
    bool erase(std::string_view id);
private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace holos
