#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace holos {

// Versioned narration timing contract (#30, HolosReader #222).
// Additive over API v1 and v2 offline chapter caches: legacy readers ignore
// `timing` capability fields and optional sidecar files; new readers validate
// generation, sample rate, monotonicity, and bounds with clean block fallback.
enum class TimingGranularity { block, sentence, word };

constexpr std::string_view to_string(TimingGranularity g) noexcept {
    switch (g) {
        case TimingGranularity::block: return "block";
        case TimingGranularity::sentence: return "sentence";
        case TimingGranularity::word: return "word";
    }
    return "block";
}

inline std::optional<TimingGranularity> parse_timing_granularity(std::string_view value) noexcept {
    if (value == "block") return TimingGranularity::block;
    if (value == "sentence") return TimingGranularity::sentence;
    if (value == "word") return TimingGranularity::word;
    return std::nullopt;
}

inline constexpr int kLiveTimingVersion = 1;
inline constexpr std::string_view kLiveTimingWireFormat = "framed-v1";
inline constexpr std::string_view kLiveTimedMediaType = "application/vnd.holos.timed-audio.v1";
inline constexpr std::uint8_t kLiveFrameAudio = 0x01;
inline constexpr std::uint8_t kLiveFrameTimingSpan = 0x02;
inline constexpr std::uint8_t kLiveFrameTimingEnd = 0x03;

// Shared offline timing sidecar envelope (#124): bounded to match Reader's 2 MiB download cap
// and stay safely below Reader's BoundedJson 200,000-value structural budget.
inline constexpr std::size_t kOfflineTimingMaxSidecarBytes = 2u * 1024u * 1024u;
inline constexpr std::size_t kOfflineTimingMaxJsonValues = 190000;

struct TimingCapability {
    int version = 1;
    TimingGranularity granularity = TimingGranularity::block;
    std::string coordinate_space = "decoded_presentation_frames";
    std::string text_units = "utf16_original";
    std::string sidecar_artifact; // non-empty for offline Save Audio descriptors
    std::string wire_format;      // non-empty for live Play framed timing descriptors
    std::size_t max_sidecar_bytes = 0;
    std::size_t max_sidecar_json_values = 0;
};

inline nlohmann::json to_json(const TimingCapability& cap) {
    nlohmann::json out{
        {"version", cap.version},
        {"granularity", to_string(cap.granularity)},
        {"coordinateSpace", cap.coordinate_space},
        {"textUnits", cap.text_units},
    };
    if (!cap.sidecar_artifact.empty()) {
        out["sidecar"] = cap.sidecar_artifact;
        if (cap.max_sidecar_bytes > 0) {
            out["maxSidecarBytes"] = cap.max_sidecar_bytes;
        }
        if (cap.max_sidecar_json_values > 0) {
            out["maxSidecarJsonValues"] = cap.max_sidecar_json_values;
        }
    }
    if (!cap.wire_format.empty()) {
        out["wireFormat"] = cap.wire_format;
    }
    return out;
}

inline TimingCapability default_timing_capability(
    bool is_live, TimingGranularity granularity = TimingGranularity::block,
    std::string_view live_wire_format = {}) {
    TimingCapability cap;
    cap.version = 1;
    // Advertises the verified granularity of the selected engine profile separately for
    // Live Play and Offline Save (e.g. "sentence" for HolosTTS speech-span emission;
    // "block" for Supertonic 3). Word granularity is never advertised without a verified aligner.
    cap.granularity = (is_live && live_wire_format.empty()) ? TimingGranularity::block : granularity;
    if (!is_live) {
        cap.sidecar_artifact = "chapter.wav.timing.v1.json";
        cap.max_sidecar_bytes = kOfflineTimingMaxSidecarBytes;
        cap.max_sidecar_json_values = kOfflineTimingMaxJsonValues;
    } else if (!live_wire_format.empty()) {
        cap.wire_format = std::string(live_wire_format);
    }
    return cap;
}

inline nlohmann::json live_timing_span_json(
    TimingGranularity granularity, std::string_view text_units, unsigned sample_rate,
    std::size_t utf16_start, std::size_t utf16_end,
    std::uint64_t start_frame, std::uint64_t end_frame) {
    return nlohmann::json{
        {"version", kLiveTimingVersion},
        {"granularity", to_string(granularity)},
        {"textUnits", text_units},
        {"sampleRate", sample_rate},
        {"utf16Start", utf16_start},
        {"utf16End", utf16_end},
        {"startFrame", start_frame},
        {"endFrame", end_frame},
    };
}

inline nlohmann::json live_timing_end_json(
    TimingGranularity granularity, std::string_view text_units, unsigned sample_rate,
    std::uint64_t speech_frames, std::uint64_t break_frames, std::size_t span_count,
    std::optional<std::uint16_t> opus_pre_skip_48k = std::nullopt) {
    nlohmann::json out{
        {"version", kLiveTimingVersion},
        {"granularity", to_string(granularity)},
        {"textUnits", text_units},
        {"sampleRate", sample_rate},
        {"speechFrames", speech_frames},
        {"breakFrames", break_frames},
        {"totalFrames", speech_frames + break_frames},
        {"spanCount", span_count},
    };
    if (opus_pre_skip_48k.has_value()) {
        out["preSkip48k"] = *opus_pre_skip_48k;
        out["opusOutputSampleRate"] = 48000;
    }
    return out;
}

struct TimedSpan {
    std::size_t utf16_start = 0;
    std::size_t utf16_end = 0;
    std::uint64_t start_frame = 0;
    std::uint64_t end_frame = 0;
};

struct BlockTiming {
    int block_id = -1;
    TimingGranularity granularity = TimingGranularity::block;
    std::uint64_t start_frame = 0;
    std::uint64_t speech_frames = 0;
    std::vector<TimedSpan> spans;
};

struct ChapterTimingSidecar {
    int version = 1;
    std::string generation;
    unsigned sample_rate = 0;
    std::uint64_t data_bytes = 0;
    std::size_t block_count = 0;
    std::string text_units = "utf16_original";
    std::vector<BlockTiming> blocks;
};

inline nlohmann::json block_timing_to_json(const BlockTiming& blk) {
    nlohmann::json spans = nlohmann::json::array();
    for (const auto& sp : blk.spans) {
        spans.push_back({
            {"utf16Start", sp.utf16_start},
            {"utf16End", sp.utf16_end},
            {"startFrame", sp.start_frame},
            {"endFrame", sp.end_frame},
        });
    }
    return nlohmann::json{
        {"blockId", blk.block_id},
        {"granularity", to_string(blk.granularity)},
        {"startFrame", blk.start_frame},
        {"speechFrames", blk.speech_frames},
        {"spans", std::move(spans)},
    };
}

inline nlohmann::json to_json(const ChapterTimingSidecar& sidecar) {
    nlohmann::json blocks = nlohmann::json::array();
    for (const auto& blk : sidecar.blocks) {
        blocks.push_back(block_timing_to_json(blk));
    }
    nlohmann::json out{
        {"version", sidecar.version},
        {"generation", sidecar.generation},
        {"sampleRate", sidecar.sample_rate},
        {"dataBytes", sidecar.data_bytes},
        {"blockCount", sidecar.block_count},
        {"textUnits", sidecar.text_units.empty() ? "utf16_original" : sidecar.text_units},
        {"blocks", std::move(blocks)},
    };
    return out;
}

inline std::size_t count_chapter_timing_json_values(const ChapterTimingSidecar& sidecar) noexcept {
    std::size_t values = 8;
    for (const auto& blk : sidecar.blocks) {
        values += 6 + blk.spans.size() * 5;
    }
    return values;
}

// Serializes a ChapterTimingSidecar strictly within max_bytes and max_values (#124).
// If the full sentence-level payload exceeds either limit, preserves verified sentence spans
// for leading blocks within budget and downgrades remaining blocks to explicit block-level
// fallback (granularity="block", spans=[]). Returns std::nullopt if even block-level headers
// exceed the budget.
inline std::optional<std::string> serialize_bounded_chapter_timing_json(
    const ChapterTimingSidecar& sidecar,
    std::size_t max_bytes = kOfflineTimingMaxSidecarBytes,
    std::size_t max_values = kOfflineTimingMaxJsonValues) {
    std::string full = to_json(sidecar).dump();
    if (full.size() <= max_bytes && count_chapter_timing_json_values(sidecar) <= max_values) {
        return full;
    }

    ChapterTimingSidecar compacted;
    compacted.version = sidecar.version;
    compacted.generation = sidecar.generation;
    compacted.sample_rate = sidecar.sample_rate;
    compacted.data_bytes = sidecar.data_bytes;
    compacted.block_count = sidecar.block_count;
    compacted.text_units = sidecar.text_units;
    compacted.blocks.reserve(sidecar.blocks.size());
    for (const auto& blk : sidecar.blocks) {
        BlockTiming fallback;
        fallback.block_id = blk.block_id;
        fallback.granularity = TimingGranularity::block;
        fallback.start_frame = blk.start_frame;
        fallback.speech_frames = blk.speech_frames;
        compacted.blocks.push_back(std::move(fallback));
    }

    std::size_t cur_bytes = to_json(compacted).dump().size();
    std::size_t cur_values = count_chapter_timing_json_values(compacted);
    if (cur_bytes > max_bytes || cur_values > max_values) {
        return std::nullopt;
    }

    for (std::size_t i = 0; i < sidecar.blocks.size(); ++i) {
        const auto& src = sidecar.blocks[i];
        if (src.granularity == TimingGranularity::block || src.spans.empty()) continue;
        const std::size_t base_blk_bytes = block_timing_to_json(compacted.blocks[i]).dump().size();
        const std::size_t full_blk_bytes = block_timing_to_json(src).dump().size();
        const std::size_t delta_bytes = full_blk_bytes > base_blk_bytes ? (full_blk_bytes - base_blk_bytes) : 0;
        const std::size_t delta_values = src.spans.size() * 5;
        if (cur_bytes + delta_bytes <= max_bytes && cur_values + delta_values <= max_values) {
            compacted.blocks[i] = src;
            cur_bytes += delta_bytes;
            cur_values += delta_values;
        }
    }

    std::string out = to_json(compacted).dump();
    if (out.size() > max_bytes || count_chapter_timing_json_values(compacted) > max_values) {
        return std::nullopt;
    }
    return out;
}

struct ExpectedBlockTiming {
    int block_id = -1;
    std::uint64_t start_frame = 0;
    std::uint64_t speech_frames = 0;
    std::size_t original_utf16_len = 0;
};

inline std::uint64_t scale_presentation_frames(std::uint64_t frames, unsigned from_rate, unsigned to_rate) noexcept {
    if (from_rate == 0 || to_rate == 0) return 0;
    if (from_rate == to_rate) return frames;
    return (frames * static_cast<std::uint64_t>(to_rate)) / static_cast<std::uint64_t>(from_rate);
}

inline std::optional<ChapterTimingSidecar> parse_chapter_timing_json(std::string_view raw) {
    const auto doc = nlohmann::json::parse(raw, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) return std::nullopt;
    if (!doc.contains("version") || !doc["version"].is_number_integer()) return std::nullopt;
    if (!doc.contains("generation") || !doc["generation"].is_string()) return std::nullopt;
    if (!doc.contains("sampleRate") || !doc["sampleRate"].is_number_unsigned()) return std::nullopt;
    if (!doc.contains("dataBytes") || !doc["dataBytes"].is_number_unsigned()) return std::nullopt;
    if (!doc.contains("blockCount") || !doc["blockCount"].is_number_unsigned()) return std::nullopt;
    if (!doc.contains("blocks") || !doc["blocks"].is_array()) return std::nullopt;

    ChapterTimingSidecar sidecar;
    sidecar.version = doc["version"].get<int>();
    sidecar.generation = doc["generation"].get<std::string>();
    sidecar.sample_rate = doc["sampleRate"].get<unsigned>();
    sidecar.data_bytes = doc["dataBytes"].get<std::uint64_t>();
    sidecar.block_count = doc["blockCount"].get<std::size_t>();
    if (doc.contains("textUnits") && doc["textUnits"].is_string()) {
        sidecar.text_units = doc["textUnits"].get<std::string>();
    }

    for (const auto& item : doc["blocks"]) {
        if (!item.is_object()) return std::nullopt;
        if (!item.contains("blockId") || !item["blockId"].is_number_integer()) return std::nullopt;
        if (!item.contains("granularity") || !item["granularity"].is_string()) return std::nullopt;
        if (!item.contains("startFrame") || !item["startFrame"].is_number_unsigned()) return std::nullopt;
        if (!item.contains("speechFrames") || !item["speechFrames"].is_number_unsigned()) return std::nullopt;
        const auto gran = parse_timing_granularity(item["granularity"].get<std::string_view>());
        if (!gran) return std::nullopt;

        BlockTiming blk;
        blk.block_id = item["blockId"].get<int>();
        blk.granularity = *gran;
        blk.start_frame = item["startFrame"].get<std::uint64_t>();
        blk.speech_frames = item["speechFrames"].get<std::uint64_t>();

        if (item.contains("spans")) {
            if (!item["spans"].is_array()) return std::nullopt;
            for (const auto& sp : item["spans"]) {
                if (!sp.is_object()) return std::nullopt;
                if (!sp.contains("utf16Start") || !sp["utf16Start"].is_number_unsigned()) return std::nullopt;
                if (!sp.contains("utf16End") || !sp["utf16End"].is_number_unsigned()) return std::nullopt;
                if (!sp.contains("startFrame") || !sp["startFrame"].is_number_unsigned()) return std::nullopt;
                if (!sp.contains("endFrame") || !sp["endFrame"].is_number_unsigned()) return std::nullopt;
                blk.spans.push_back(TimedSpan{
                    sp["utf16Start"].get<std::size_t>(),
                    sp["utf16End"].get<std::size_t>(),
                    sp["startFrame"].get<std::uint64_t>(),
                    sp["endFrame"].get<std::uint64_t>(),
                });
            }
        }
        sidecar.blocks.push_back(std::move(blk));
    }
    return sidecar;
}

// Validates a parsed chapter timing sidecar against the verified chapter audio.
// Returns std::nullopt on chapter-level contract violation (wrong version,
// generation, sample rate, byte length, or block coverage/truncation).
// For individual blocks whose spans are untrustworthy or invalid (non-monotonic,
// out-of-bounds frames, or invalid UTF-16 ranges), cleanly downgrades that block
// to TimingGranularity::block with empty spans while keeping sibling blocks valid.
inline std::optional<ChapterTimingSidecar> validate_chapter_timing(
    const ChapterTimingSidecar& input,
    std::string_view expected_generation,
    unsigned expected_rate,
    std::uint64_t expected_data_bytes,
    const std::vector<ExpectedBlockTiming>& expected_blocks) {
    if (input.version != 1) return std::nullopt;
    if (expected_generation.empty() || input.generation != expected_generation) return std::nullopt;
    if (expected_rate == 0 || input.sample_rate != expected_rate) return std::nullopt;
    if (expected_data_bytes == 0 || input.data_bytes != expected_data_bytes) return std::nullopt;
    if (input.block_count != expected_blocks.size() || input.blocks.size() != expected_blocks.size()) {
        return std::nullopt;
    }

    ChapterTimingSidecar validated;
    validated.version = input.version;
    validated.generation = input.generation;
    validated.sample_rate = input.sample_rate;
    validated.data_bytes = input.data_bytes;
    validated.block_count = input.block_count;
    validated.blocks.reserve(expected_blocks.size());

    for (std::size_t i = 0; i < expected_blocks.size(); ++i) {
        const auto& exp = expected_blocks[i];
        const auto& blk = input.blocks[i];
        if (blk.block_id != exp.block_id ||
            blk.start_frame != exp.start_frame ||
            blk.speech_frames != exp.speech_frames) {
            return std::nullopt;
        }
        BlockTiming out;
        out.block_id = blk.block_id;
        out.start_frame = blk.start_frame;
        out.speech_frames = blk.speech_frames;

        if (blk.granularity == TimingGranularity::block || blk.spans.empty()) {
            out.granularity = TimingGranularity::block;
            validated.blocks.push_back(std::move(out));
            continue;
        }

        bool spans_valid = true;
        std::uint64_t prev_end_frame = 0;
        for (const auto& sp : blk.spans) {
            if (sp.utf16_end <= sp.utf16_start || sp.utf16_end > exp.original_utf16_len) {
                spans_valid = false;
                break;
            }
            if (sp.end_frame <= sp.start_frame || sp.start_frame < prev_end_frame || sp.end_frame > exp.speech_frames) {
                spans_valid = false;
                break;
            }
            prev_end_frame = sp.end_frame;
        }
        if (spans_valid) {
            out.granularity = blk.granularity;
            out.spans = blk.spans;
        } else {
            out.granularity = TimingGranularity::block;
        }
        validated.blocks.push_back(std::move(out));
    }
    return validated;
}

} // namespace holos
