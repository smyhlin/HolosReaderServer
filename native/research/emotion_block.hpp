#pragma once
#include "holos/speech.hpp"
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace holos::research {
inline constexpr std::uint32_t emotion_prepared_block_version=2;
inline constexpr std::uint32_t emotion_voice_transition_pause_ms=135;
inline constexpr std::string_view emotion_mode="reader-prepared-v1";
inline constexpr std::string_view emotion_option="emotion-pacing-f16-block-v2";
inline constexpr std::size_t emotion_token_cap=128, emotion_segment_cap=8,
                             emotion_text_cap=16384, emotion_job_block_cap=64;
inline constexpr std::uint32_t emotion_rate=24000;
inline constexpr std::string_view pinned_f16_graph_sha="c8084d3707bf08163156d05759d63fea37d92aed199f0f3b41b9d3cbefcf5e43";
inline constexpr std::string_view pinned_f16_tokenizer_sha="b74659c780d49afad7a7b9799868f75cbd3014fb6c34956e85a793028d38094a";
inline constexpr std::uintmax_t pinned_f16_graph_bytes=1120224008;
inline constexpr std::string_view pinned_f16_source="ukr-detect/ukr-emotions-classifier";
inline constexpr std::string_view pinned_f16_source_revision="8cf6200a552858dddfd7867762a16614cb9b6749";
struct Voice {
    std::string_view id, recipe, offline_recipe, adaptive_offline_recipe;
    HolosPreset preset;
};
struct Segment {
    std::string text, voice, recipe;
    bool sentence_end=false;
};
struct Block {
    std::uint32_t chapter=0, id=0, speed_milli=1000;
    std::string preparation_revision, emotion_recipe;
    std::vector<Segment> pieces;
};
struct Digest {
    std::array<unsigned char,32> bytes{};
    std::string hex() const;
    bool operator==(const Digest&) const=default;
};
struct Decision {
    Digest input,joined,output;
    std::uint32_t speed_milli=0, pause_ms=0;
};
using Clock=std::chrono::steady_clock;
using Stop=std::function<bool()>;
using Logits=std::array<float,7>;
struct BlockError:std::runtime_error{using std::runtime_error::runtime_error;};
enum class Access { live, save };
class PacingClassifier {
public:
    virtual ~PacingClassifier()=default;
    virtual std::vector<std::int64_t> tokens(std::string_view) const=0;
    virtual Logits run(std::string_view,Access,Clock::time_point,const Stop&)=0;
};
class EmotionClassifier final : public PacingClassifier {
public:
    EmotionClassifier(const std::filesystem::path& graph, const std::filesystem::path& tokenizer,
                      const std::filesystem::path& ort, bool quantized=false);
    ~EmotionClassifier() override;
    EmotionClassifier(const EmotionClassifier&)=delete;
    EmotionClassifier& operator=(const EmotionClassifier&)=delete;
    std::vector<std::int64_t> tokens(std::string_view text) const override;
    Logits run(std::string_view text, Access access, Clock::time_point deadline, const Stop& cancelled) override;
private:
    struct State;
    std::unique_ptr<State> state_;
};
// The ordinary gateway can query the original Ukrainian classifier
// independently of the models that synthesize the selected voices.
struct ParagraphTempo { std::uint32_t speed_milli, pause_ms; };
inline constexpr std::string_view paragraph_pacing_recipe=
    "ukr-emotions-int8-paragraph-d20b9fa7-v1";
class ParagraphPacing {
public:
    ParagraphPacing(const std::filesystem::path& assets,const std::filesystem::path& ort);
    ParagraphTempo estimate(std::span<const std::string_view> prepared,double speed, Access access,
                            const Stop& cancelled);
private:
    EmotionClassifier classifier_;
};
Digest sha256(std::string_view source);
std::string profile_recipe(std::span<const Voice> allowlist);
std::string exact_join(const Block& block);
Digest block_input(const Block& block);
Digest ordered_plan(std::string_view domain,std::span<const Block> blocks,std::span<const Digest> digests);
Decision choose(const Block&,std::string_view joined,const Logits&);
// Binds final decisions to ordered input plan, exact accepted bytes and authenticated artifact receipts.
Digest final_receipt(const Digest& request,const Digest& input_plan,const Digest& pacing_plan,
                     std::span<const Digest> ordered_artifact_digests);
class BlockEngine {
public:
    BlockEngine(PacingClassifier& classifier, SpeechModel& synth,
                std::span<const Voice> voices, bool offline_mode = false);
    Decision plan(const Block&,Access,Clock::time_point deadline,const Stop&);
    void render(const Block&,const Decision&,const Stop&,const SpeechModel::Emit&);
    std::string recipe() const;
    void check_input(const Block&) const;
private:
    const Voice& voice(const Segment&) const;
    void validate(const Block&) const;
    PacingClassifier& classifier_;
    SpeechModel& synth_;
    std::vector<Voice> voices_;
    bool offline_mode_=false;
};
// Exact model policy, exposed only to this asset-gated research executable.
} // namespace holos::research
