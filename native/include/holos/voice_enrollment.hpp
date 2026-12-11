#pragma once

#include "holos/owner_store.hpp"
#include "holos/voice_encoder.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace holos {

struct PrivateVoice {
    std::string id;
    std::shared_ptr<const SpeakerEmbedding> speaker;
    std::string recipe;
};

struct PrivateVoiceCatalogSnapshot {
    std::uint64_t catalog_generation = 0;
    std::vector<PrivateVoice> voices;
};

class VoiceEnrollmentError : public RuntimeError {
public:
    VoiceEnrollmentError(int status, const char* code) : RuntimeError(code), status(status) {}
    const int status;
};

// Owner-partitioned private voice registry.
// Preserves backward compatibility with legacy single-owner flat records under default_single_owner_id,
// while isolating multi-owner records under <directory>/owners/<owner_id>/.
class VoiceEnrollment {
public:
    using Cancel = std::function<bool()>;
    using Extractor = std::function<SpeakerEmbedding(std::string_view wav)>;

    VoiceEnrollment(const std::filesystem::path& directory, const std::filesystem::path& model,
                    const std::filesystem::path& ort);
    // Test / custom-extractor constructor exercising real on-disk atomic storage and isolation.
    VoiceEnrollment(const std::filesystem::path& directory, Extractor extractor);
    ~VoiceEnrollment();

    std::vector<PrivateVoice> list(std::string_view owner_id = default_single_owner_id) const;
    std::uint64_t catalog_generation(std::string_view owner_id = default_single_owner_id) const;
    PrivateVoiceCatalogSnapshot snapshot(std::string_view owner_id = default_single_owner_id) const;
    PrivateVoice enroll(std::string_view key, std::string_view fingerprint, std::string_view wav,
                        const Cancel& cancelled,
                        std::string_view owner_id = default_single_owner_id,
                        std::size_t max_voices = default_owner_max_private_voices);
    bool erase(std::string_view id, std::string_view owner_id = default_single_owner_id);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace holos
