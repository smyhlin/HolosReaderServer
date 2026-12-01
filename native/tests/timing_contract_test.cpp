#include "timing_contract.hpp"
#include <cassert>
#include <iostream>
#include <string>
#include <vector>

using namespace holos;

int main() {
    // 1. Separate Play vs Save capability advertisement
    const auto live_cap = to_json(default_timing_capability(true));
    const auto save_cap = to_json(default_timing_capability(false));
    assert(live_cap.at("version") == 1);
    assert(live_cap.at("granularity") == "block");
    assert(live_cap.at("coordinateSpace") == "decoded_presentation_frames");
    assert(live_cap.at("textUnits") == "utf16_original");
    assert(!live_cap.contains("sidecar"));

    assert(save_cap.at("version") == 1);
    assert(save_cap.at("granularity") == "block");
    assert(save_cap.at("sidecar") == "chapter.wav.timing.v1.json");

    // 2. Old/new contract fixture with Ukrainian punctuation, expanded date/rank,
    //    combining acute accent, and one untrustworthy block falling back cleanly.
    // Block 2: "22.08.2025 — ранг S+, Му\u0301дрого!" (UTF-16 length = 31)
    // Block 7: Supertonic / untrustworthy block with granularity="block"
    // Block 11: Corrupted non-monotonic spans -> must cleanly downgrade to block-only
    const std::string fixture = R"json({
      "version": 1,
      "generation": "gen-abc123",
      "sampleRate": 24000,
      "dataBytes": 144000,
      "blockCount": 3,
      "blocks": [
        {
          "blockId": 2,
          "granularity": "word",
          "startFrame": 0,
          "speechFrames": 24000,
          "spans": [
            {"utf16Start": 0, "utf16End": 10, "startFrame": 0, "endFrame": 12000},
            {"utf16Start": 13, "utf16End": 17, "startFrame": 12600, "endFrame": 16000},
            {"utf16Start": 18, "utf16End": 20, "startFrame": 16000, "endFrame": 19500},
            {"utf16Start": 22, "utf16End": 30, "startFrame": 19800, "endFrame": 24000}
          ]
        },
        {
          "blockId": 7,
          "granularity": "block",
          "startFrame": 30240,
          "speechFrames": 12000,
          "spans": []
        },
        {
          "blockId": 11,
          "granularity": "word",
          "startFrame": 48480,
          "speechFrames": 18000,
          "spans": [
            {"utf16Start": 0, "utf16End": 4, "startFrame": 5000, "endFrame": 9000},
            {"utf16Start": 5, "utf16End": 9, "startFrame": 8000, "endFrame": 12000}
          ]
        }
      ]
    })json";

    const auto parsed = parse_chapter_timing_json(fixture);
    assert(parsed.has_value());

    const std::vector<ExpectedBlockTiming> expected{
        {2, 0, 24000, 31},
        {7, 30240, 12000, 18},
        {11, 48480, 18000, 10},
    };
    const auto validated = validate_chapter_timing(*parsed, "gen-abc123", 24000, 144000, expected);
    assert(validated.has_value());
    assert(validated->blocks.size() == 3);
    assert(validated->blocks[0].granularity == TimingGranularity::word);
    assert(validated->blocks[0].spans.size() == 4);
    assert(validated->blocks[1].granularity == TimingGranularity::block);
    assert(validated->blocks[1].spans.empty());
    // Block 11 had non-monotonic spans (8000 < 9000) -> clean block fallback
    assert(validated->blocks[2].granularity == TimingGranularity::block);
    assert(validated->blocks[2].spans.empty());

    // 3. Reject chapter-level generation, sample-rate, dataBytes, and truncation mismatches
    assert(!validate_chapter_timing(*parsed, "gen-other", 24000, 144000, expected).has_value());
    assert(!validate_chapter_timing(*parsed, "gen-abc123", 48000, 144000, expected).has_value());
    assert(!validate_chapter_timing(*parsed, "gen-abc123", 24000, 99999, expected).has_value());
    assert(!parse_chapter_timing_json(fixture.substr(0, fixture.size() / 2)).has_value());

    // 4. Reject out-of-bounds frame or UTF-16 range via clean block fallback
    auto oob = *parsed;
    oob.blocks[0].spans.back().end_frame = 24001; // exceeds speechFrames=24000
    const auto val_oob = validate_chapter_timing(oob, "gen-abc123", 24000, 144000, expected);
    assert(val_oob.has_value());
    assert(val_oob->blocks[0].granularity == TimingGranularity::block);

    auto utf16_oob = *parsed;
    utf16_oob.blocks[0].spans.back().utf16_end = 32; // exceeds original_utf16_len=31
    const auto val_u16 = validate_chapter_timing(utf16_oob, "gen-abc123", 24000, 144000, expected);
    assert(val_u16.has_value());
    assert(val_u16->blocks[0].granularity == TimingGranularity::block);

    // 5. Presentation frame scaling across 24 kHz <-> 48 kHz (FlashSR / Opus)
    assert(scale_presentation_frames(24000, 24000, 48000) == 48000);
    assert(scale_presentation_frames(48000, 48000, 24000) == 24000);
    assert(scale_presentation_frames(30240, 24000, 48000) == 60480);

    std::cout << "timing_contract_test passed\n";
    return 0;
}
