#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <openssl/evp.h>
#include "timing_contract.hpp"
#ifdef HOLOS_OGG_OPUS
#include "opus_ogg.hpp"
#endif

namespace holos {

inline constexpr std::string_view timing_sidecar_name = "chapter.wav.timing.v1.json";

inline std::string hex_digest(std::span<const unsigned char> bytes) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    result.reserve(2 * bytes.size());
    for (auto x : bytes) { result.push_back(hex[x >> 4]); result.push_back(hex[x & 15]); }
    return result;
}

struct Artifact {
    uint64_t bytes = 0;
    std::string sha256;
};

inline Artifact measure_artifact(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!file || !hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("artifact_hash");
    std::array<char, 64 * 1024> buffer;
    Artifact artifact;
    while (file.read(buffer.data(), buffer.size()) || file.gcount()) {
        const auto count = static_cast<size_t>(file.gcount());
        if (EVP_DigestUpdate(hash.get(), buffer.data(), count) != 1) throw std::runtime_error("artifact_hash");
        artifact.bytes += count;
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest;
    unsigned size = 0;
    if (file.bad() || !file.eof() || EVP_DigestFinal_ex(hash.get(), digest.data(), &size) != 1 || size != 32)
        throw std::runtime_error("artifact_hash");
    artifact.sha256 = hex_digest(std::span(digest).first(size));
    return artifact;
}

// The caller owns a new, private directory for this generation. Only a
// completed generation may be served. Dropping the caller's directory also
// disposes of an interrupted render.
struct ChapterLimitError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class ChapterWriter {
    std::filesystem::path dir_;
    std::ofstream wav_, index_;
    uint32_t bytes_ = 0, start_ = 0, blocks_ = 0;
    int previous_ = -1;
    unsigned rate_;
    bool ogg_opus_ = false;
    bool open_ = false, published_ = false;
    std::string timing_generation_;
    std::string timing_text_units_ = "utf16_original";
    std::vector<BlockTiming> block_timings_;
#ifdef HOLOS_OGG_OPUS
    std::optional<OggOpusStreamEncoder> ogg_encoder_;
#endif
    static constexpr uint32_t byte_limit = 256u * 1024 * 1024;
    void word(uint32_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i) wav_.put(static_cast<char>(value >> (8 * i)));
    }

    std::optional<Artifact> publish_timing_sidecar() {
        if (timing_generation_.empty()) return std::nullopt;
        const auto staged = dir_ / "chapter.wav.timing.v1.json.part";
        const auto final = dir_ / timing_sidecar_name;
        const auto payload = serialize_bounded_chapter_timing_json(ChapterTimingSidecar{
            .generation = std::move(timing_generation_),
            .sample_rate = rate_,
            .data_bytes = bytes_,
            .block_count = blocks_,
            .text_units = std::move(timing_text_units_),
            .blocks = std::move(block_timings_),
        });
        if (!payload.has_value()) {
            std::error_code ec;
            std::filesystem::remove_all(staged, ec);
            std::filesystem::remove_all(final, ec);
            return std::nullopt;
        }
        try {
            std::ofstream out;
            out.exceptions(std::ios::badbit | std::ios::failbit);
            out.open(staged, std::ios::binary);
            out << *payload;
            out.close();
            auto artifact = measure_artifact(staged);
            if (artifact.bytes != payload->size()) throw std::runtime_error("artifact_size");
            std::filesystem::rename(staged, final);
            return artifact;
        } catch (const std::runtime_error&) {
            // Only a measured, promoted sidecar gets a receipt. If the filesystem
            // also rejects cleanup, the private chapter directory still isn't a download route.
            std::error_code ec;
            std::filesystem::remove_all(staged, ec);
            std::filesystem::remove_all(final, ec);
            return std::nullopt;
        }
    }
public:
    explicit ChapterWriter(const std::filesystem::path& dir, unsigned rate=24000, bool ogg_opus=false)
        : dir_(dir), rate_(rate), ogg_opus_(ogg_opus) {
        if (rate!=24000 && rate!=44100 && rate!=48000) throw std::runtime_error("invalid_rate");
        if (ogg_opus_) {
#ifdef HOLOS_OGG_OPUS
            if (rate_ != 24000 && rate_ != 48000) throw std::runtime_error("unsupported_audio_format");
#else
            throw std::runtime_error("unsupported_audio_format");
#endif
        }
        if (!std::filesystem::create_directory(dir)) throw std::runtime_error("generation_exists");
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all);
        wav_.exceptions(std::ios::badbit | std::ios::failbit);
        index_.exceptions(std::ios::badbit | std::ios::failbit);
        index_.open(dir / "chapter.wav.idx.part", std::ios::binary);
        if (ogg_opus_) {
#ifdef HOLOS_OGG_OPUS
            wav_.open(dir / "chapter.ogg.part", std::ios::binary);
            ogg_encoder_.emplace(static_cast<int>(rate_), [this](std::span<const std::uint8_t> page) {
                wav_.write(reinterpret_cast<const char*>(page.data()), static_cast<std::streamsize>(page.size()));
                return static_cast<bool>(wav_);
            });
#endif
        } else {
            wav_.open(dir / "chapter.wav.part", std::ios::binary);
            wav_.write("RIFF", 4); word(0, 4); wav_.write("WAVEfmt ", 8);
            word(16, 4); word(1, 2); word(1, 2); word(rate_, 4);
            word(rate_*2, 4); word(2, 2); word(16, 2); wav_.write("data", 4); word(0, 4);
        }
    }
    void begin(int id) {
        if (published_ || open_ || id <= previous_) throw std::runtime_error("invalid_block");
        previous_ = id;
        start_ = bytes_ / 2;
        open_ = true;
    }
    void append(std::span<const int16_t> samples) {
        if (!open_ || samples.size() > (byte_limit - bytes_) / 2)
            throw ChapterLimitError("chapter_limit");
        if (ogg_opus_) {
#ifdef HOLOS_OGG_OPUS
            if (!ogg_encoder_->push_pcm(samples)) throw std::runtime_error("opus_encode_failed");
#endif
        } else {
            for (auto sample : samples) word(static_cast<uint16_t>(sample), 2);
        }
        bytes_ += static_cast<uint32_t>(samples.size_bytes());
    }
    void configure_timing(std::string generation, std::string text_units = "utf16_original") {
        if (published_) throw std::runtime_error("already_published");
        timing_generation_ = std::move(generation);
        timing_text_units_ = text_units.empty() ? "utf16_original" : std::move(text_units);
    }
    void finish_block(unsigned pause_ms=260, TimingGranularity granularity=TimingGranularity::block,
                      std::vector<TimedSpan> spans={}) {
        auto speech = bytes_ / 2 - start_;
        if (!open_ || !speech) throw std::runtime_error("empty_block");
        index_ << previous_ << '\t' << start_ << '\t' << speech << '\n';
        BlockTiming bt;
        bt.block_id = previous_;
        bt.start_frame = start_;
        bt.speech_frames = speech;
        if (granularity != TimingGranularity::block && !spans.empty()) {
            bool valid = true;
            std::uint64_t prev_end = 0;
            for (const auto& sp : spans) {
                if (sp.utf16_end <= sp.utf16_start || sp.end_frame <= sp.start_frame ||
                    sp.start_frame < prev_end || sp.end_frame > speech) {
                    valid = false;
                    break;
                }
                prev_end = sp.end_frame;
            }
            if (valid) {
                bt.granularity = granularity;
                bt.spans = std::move(spans);
            }
        }
        block_timings_.push_back(std::move(bt));
        static constexpr std::array<int16_t, 48000*260/1000> pause{};
        append(std::span(pause).first(rate_*pause_ms/1000));
        ++blocks_;
        open_ = false;
    }
    std::optional<Artifact> publish() {
        if (open_ || !blocks_ || published_) throw std::runtime_error("incomplete_chapter");
        if (ogg_opus_) {
#ifdef HOLOS_OGG_OPUS
            if (!ogg_encoder_->finish()) throw std::runtime_error("opus_encode_failed");
#endif
        } else {
            wav_.seekp(4); word(bytes_ + 36, 4);
            wav_.seekp(40); word(bytes_, 4);
        }
        wav_.close(); index_.close();

        const auto audio = dir_ / (ogg_opus_ ? "chapter.ogg" : "chapter.wav");
        const auto audio_part = dir_ / (ogg_opus_ ? "chapter.ogg.part" : "chapter.wav.part");
        const auto index_part = dir_ / "chapter.wav.idx.part";
        const auto ready_part = dir_ / "chapter.wav.ready.part";
        std::ofstream ready;
        ready.exceptions(std::ios::badbit | std::ios::failbit);
        ready.open(ready_part, std::ios::binary);
        ready << "version=2\nsampleRate=" << rate_ << "\ndataBytes=" << bytes_ << "\nblockCount=" << blocks_ << '\n';
#ifdef HOLOS_OGG_OPUS
        if (ogg_opus_) {
            const auto ogg = measure_artifact(audio_part);
            const auto idx = measure_artifact(index_part);
            ready << "audioFormat=ogg_opus\naudioFile=chapter.ogg\naudioBytes=" << ogg.bytes
                  << "\naudioSha256=" << ogg.sha256 << "\nindexBytes=" << idx.bytes
                  << "\nindexSha256=" << idx.sha256 << "\npreSkip48k=" << ogg_encoder_->pre_skip_48k() << '\n';
        }
#endif
        ready.close();
        std::filesystem::rename(audio_part, audio);
        std::filesystem::rename(index_part, dir_ / "chapter.wav.idx");
        auto timing = publish_timing_sidecar();
        std::filesystem::rename(ready_part, dir_ / "chapter.wav.ready");
        published_ = true;
        return timing;
    }
};
}
