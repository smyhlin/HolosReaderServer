#include "frontend.hpp"
#include "speech_span.hpp"
#include "timing_contract.hpp"
#include <cassert>
#include <iostream>
#include <stdexcept>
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
    assert(!save_cap.contains("wireFormat"));

    const auto live_sent_cap = to_json(default_timing_capability(true, TimingGranularity::sentence, kLiveTimingWireFormat));
    assert(live_sent_cap.at("version") == 1);
    assert(live_sent_cap.at("granularity") == "sentence");
    assert(live_sent_cap.at("wireFormat") == "framed-v1");
    assert(!live_sent_cap.contains("sidecar"));

    const auto span_j = live_timing_span_json(TimingGranularity::sentence, "utf16_prepared", 24000, 0, 21, 0, 12000);
    assert(span_j.at("version") == 1);
    assert(span_j.at("granularity") == "sentence");
    assert(span_j.at("textUnits") == "utf16_prepared");
    assert(span_j.at("sampleRate") == 24000);
    assert(span_j.at("utf16Start") == 0 && span_j.at("utf16End") == 21);
    assert(span_j.at("startFrame") == 0 && span_j.at("endFrame") == 12000);

    const auto end_pcm_j = live_timing_end_json(TimingGranularity::sentence, "utf16_prepared", 24000, 26400, 7200, 2);
    assert(end_pcm_j.at("speechFrames") == 26400);
    assert(end_pcm_j.at("breakFrames") == 7200);
    assert(end_pcm_j.at("totalFrames") == 33600);
    assert(end_pcm_j.at("spanCount") == 2);
    assert(!end_pcm_j.contains("preSkip48k"));

    const auto end_opus_j = live_timing_end_json(TimingGranularity::sentence, "utf16_prepared", 48000, 52800, 0, 2, 312);
    assert(end_opus_j.at("preSkip48k") == 312);
    assert(end_opus_j.at("opusOutputSampleRate") == 48000);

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

    // 6. Real frontend::plan_speech_spans UTF-16 exactness on repeated words, accents, and CRLF
    {
        // "Крок за кроком, крок! Друге речення." -> 2 sentences
        const std::string text = "Крок за кроком, крок! Друге речення.";
        const auto spans = frontend::plan_speech_spans(text, 180, true);
        assert(spans.size() == 2);
        assert(spans[0].text == "Крок за кроком, крок!");
        assert(spans[0].utf16_start == 0);
        assert(spans[0].utf16_end == 21);
        assert(spans[1].text == "Друге речення.");
        assert(spans[1].break_before == frontend::SpanBreak::Sentence);
        assert(spans[1].utf16_start == 22);
        assert(spans[1].utf16_end == 36);

        // Combining acute accent (U+0301 is 1 UTF-16 unit) + CRLF normalization
        const std::string accented = "Му\xCC\x81дрого!\r\n\r\nВе\xCC\x80ликого.";
        const auto acc_spans = frontend::plan_speech_spans(accented, 180, true);
        assert(acc_spans.size() == 2);
        assert(acc_spans[0].utf16_start == 0);
        assert(acc_spans[0].utf16_end == 9);
        assert(acc_spans[1].utf16_start == 13);
        assert(acc_spans[1].utf16_end == 23);
    }

    // 7. Serializer round-trip with utf16_prepared textUnits and sentence granularity
    {
        const auto sent_cap = to_json(default_timing_capability(false, TimingGranularity::sentence));
        assert(sent_cap.at("granularity") == "sentence");
        assert(sent_cap.at("sidecar") == "chapter.wav.timing.v1.json");
        assert(sent_cap.at("maxSidecarBytes") == kOfflineTimingMaxSidecarBytes);
        assert(sent_cap.at("maxSidecarJsonValues") == kOfflineTimingMaxJsonValues);
        const auto live_cap_still_block = to_json(default_timing_capability(true, TimingGranularity::sentence));
        assert(live_cap_still_block.at("granularity") == "block");
        assert(!live_cap_still_block.contains("sidecar"));

        ChapterTimingSidecar out;
        out.version = 1;
        out.generation = "0123456789abcdef0123456789abcdef01234567";
        out.sample_rate = 48000;
        out.data_bytes = 240000;
        out.block_count = 1;
        out.text_units = "utf16_prepared";
        out.blocks.push_back(BlockTiming{
            .block_id = 3,
            .granularity = TimingGranularity::sentence,
            .start_frame = 0,
            .speech_frames = 95040,
            .spans = {
                TimedSpan{0, 21, 0, 48000},
                TimedSpan{22, 36, 52800, 95040},
            },
        });
        const auto dumped = to_json(out).dump();
        const auto reparsed = parse_chapter_timing_json(dumped);
        assert(reparsed.has_value());
        assert(reparsed->text_units == "utf16_prepared");
        assert(reparsed->blocks.size() == 1);
        assert(reparsed->blocks[0].granularity == TimingGranularity::sentence);
        assert(reparsed->blocks[0].spans.size() == 2);
        const std::vector<ExpectedBlockTiming> exp{{3, 0, 95040, 36}};
        const auto val = validate_chapter_timing(*reparsed, out.generation, 48000, 240000, exp);
        assert(val.has_value());
        assert(val->blocks[0].granularity == TimingGranularity::sentence);
    }

    // 8. Bounded sidecar serialization within 2 MiB and 190k JSON values (#124)
    {
        ChapterTimingSidecar dense;
        dense.version = 1;
        dense.generation = "0123456789abcdef0123456789abcdef01234567";
        dense.sample_rate = 24000;
        dense.block_count = 1024;
        dense.text_units = "utf16_prepared";
        std::vector<ExpectedBlockTiming> exp;
        exp.reserve(1024);
        std::uint64_t cursor = 0;
        for (int b = 0; b < 1024; ++b) {
            BlockTiming blk;
            blk.block_id = b + 1;
            blk.granularity = TimingGranularity::sentence;
            blk.start_frame = cursor;
            blk.speech_frames = 36 * 10;
            for (int s = 0; s < 36; ++s) {
                const std::size_t u0 = static_cast<std::size_t>(s) * 10;
                const std::uint64_t f0 = static_cast<std::uint64_t>(s) * 10;
                blk.spans.push_back(TimedSpan{u0, u0 + 8, f0, f0 + 10});
            }
            dense.blocks.push_back(std::move(blk));
            exp.push_back({b + 1, cursor, 36 * 10, 400});
            cursor += 36 * 10 + 6240;
        }
        dense.data_bytes = cursor * 2;
        const auto uncompacted = to_json(dense).dump();
        assert(uncompacted.size() > kOfflineTimingMaxSidecarBytes);

        const auto bounded = serialize_bounded_chapter_timing_json(dense);
        assert(bounded.has_value());
        assert(bounded->size() <= kOfflineTimingMaxSidecarBytes);
        const auto parsed = parse_chapter_timing_json(*bounded);
        assert(parsed.has_value());
        assert(count_chapter_timing_json_values(*parsed) <= kOfflineTimingMaxJsonValues);
        const auto validated = validate_chapter_timing(*parsed, dense.generation, 24000, dense.data_bytes, exp);
        assert(validated.has_value());
        assert(validated->blocks.front().granularity == TimingGranularity::sentence);
        assert(validated->blocks.front().spans.size() == 36);
        assert(validated->blocks.back().granularity == TimingGranularity::block);
        assert(validated->blocks.back().spans.empty());
    }

    // 9. SpeechModel multi-window decoder emits TIMING_SPAN before first PCM chunk (#136)
    {
        auto req = [](bool cond, const char* msg) {
            if (!cond) throw std::runtime_error(msg);
        };
        class FakeMultiWindowRuntime final : public holos::Runtime {
        public:
            std::size_t decode_calls = 0;
            std::vector<Tensor> infer(Stage, const Inputs&, std::span<const std::string_view>) override {
                return {};
            }
            std::vector<Tensor> decode_windows(std::span<const DecoderWindow> windows) override {
                ++decode_calls;
                std::vector<Tensor> out;
                out.reserve(windows.size());
                for (const auto& w : windows) {
                    const auto width = static_cast<std::int64_t>(w.frame_to_token.size());
                    out.push_back(Tensor{{1, width * 600}, F32(static_cast<std::size_t>(width * 600), 0.1f)});
                }
                return out;
            }
        };
        struct Event {
            bool is_span = false;
            std::size_t u0 = 0, u1 = 0, pcm_len = 0, decode_calls = 0;
            std::uint64_t start_f = 0, end_f = 0;
        };
        auto run_span = [&](const I64& durations, frontend::SpanBreak brk, bool& emitted,
                            std::uint64_t& emitted_frames, std::size_t u0, std::size_t u1,
                            std::vector<Event>& events, FakeMultiWindowRuntime& rt) {
            int total_frames = 0;
            I64 align;
            for (std::size_t i = 0; i < durations.size(); ++i) {
                total_frames += static_cast<int>(durations[i]);
                align.resize(align.size() + static_cast<std::size_t>(durations[i]), static_cast<std::int64_t>(i));
            }
            Tensor enc0{{1, 512, static_cast<std::int64_t>(durations.size())}, F32{}};
            Tensor voice{{1, 256}, F32(256, 0.0f)};
            F32 f0(static_cast<std::size_t>(total_frames * 2), 0.0f);
            F32 energy(static_cast<std::size_t>(total_frames * 2), 0.0f);
            F32 source(static_cast<std::size_t>(total_frames * 600), 0.0f);
            const bool ok = holos::detail::decode_and_emit_speech_span(
                rt, enc0, durations, align, f0, energy, source, voice, false,
                brk, true, emitted, emitted_frames, u0, u1, true,
                [] { return false; },
                [&](std::span<const float> pcm) {
                    events.push_back({false, 0, 0, pcm.size(), rt.decode_calls, 0, 0});
                    return true;
                },
                [&](std::size_t a, std::size_t b, std::uint64_t sf, std::uint64_t ef) {
                    events.push_back({true, a, b, 0, rt.decode_calls, sf, ef});
                });
            req(ok, "s136 decode_and_emit_speech_span completed");
        };

        FakeMultiWindowRuntime rt;
        std::vector<Event> events;
        bool emitted = false;
        std::uint64_t emitted_frames = 0;
        // Sentence 1: 120 frames = 3 decoder windows -> 72,000 samples (no skip).
        run_span({1, 119}, frontend::SpanBreak::None, emitted, emitted_frames, 0, 25, events, rt);
        // Sentence 2: 80 frames = 2 decoder windows -> 48,000 samples preceded by 2,400-sample sentence pause.
        run_span({1, 79}, frontend::SpanBreak::Sentence, emitted, emitted_frames, 26, 45, events, rt);

        // Expected event order:
        // [0] Span1 emit after decode_calls==1 (BEFORE win0 PCM!) [0, 72000)
        // [1] Win0 PCM (24000)
        // [2] Win1 PCM (24000)
        // [3] Win2 PCM (24000)
        // [4] Sentence pause (2400)
        // [5] Span2 emit after decode_calls==4 (BEFORE span2 win0 PCM!) [74400, 122400)
        // [6] Span2 Win0 PCM (24000)
        // [7] Span2 Win1 PCM (24000)
        req(events.size() == 8, "s136 exact 8 events for 3+2 window spans");
        req(events[0].is_span && events[0].decode_calls == 1 &&
            events[0].start_f == 0 && events[0].end_f == 72000 &&
            events[0].u0 == 0 && events[0].u1 == 25,
            "s136 span 1 timing emitted after window 0 before any audio");
        req(!events[1].is_span && events[1].pcm_len == 24000, "s136 span 1 win 0 pcm");
        req(!events[2].is_span && events[2].pcm_len == 24000, "s136 span 1 win 1 pcm");
        req(!events[3].is_span && events[3].pcm_len == 24000, "s136 span 1 win 2 pcm");
        req(!events[4].is_span && events[4].pcm_len == 2400, "s136 inter-span sentence pause");
        req(events[5].is_span && events[5].decode_calls == 4 &&
            events[5].start_f == 74400 && events[5].end_f == 122400 &&
            events[5].u0 == 26 && events[5].u1 == 45,
            "s136 span 2 timing emitted after pause and before span 2 first PCM");
        req(!events[6].is_span && events[6].pcm_len == 24000, "s136 span 2 win 0 pcm");
        req(!events[7].is_span && events[7].pcm_len == 24000, "s136 span 2 win 1 pcm");
        req(emitted_frames == 122400, "s136 total emitted frames exact");

        // Non-zero skip trimming entire window 0 (durations[0]=50 => skip=29280 > 24000):
        // Span timing must wait until window 1 produces first audible PCM, then emit [0, 42720).
        FakeMultiWindowRuntime rt_skip;
        std::vector<Event> skip_events;
        bool skip_emitted = false;
        std::uint64_t skip_frames = 0;
        run_span({50, 70}, frontend::SpanBreak::None, skip_emitted, skip_frames, 0, 18, skip_events, rt_skip);
        req(skip_events.size() == 3, "s136 skip test skips empty win 0 cleanly");
        req(skip_events[0].is_span && skip_events[0].decode_calls == 2 &&
            skip_events[0].start_f == 0 && skip_events[0].end_f == 42720,
            "s136 skip test emits exact trimmed duration before first audible chunk");
        req(!skip_events[1].is_span && skip_events[1].pcm_len == 18720, "s136 skip win 1 remainder");
        req(!skip_events[2].is_span && skip_events[2].pcm_len == 24000, "s136 skip win 2");
        req(skip_frames == 42720, "s136 skip total emitted frames exact");
    }

    std::cout << "timing_contract_test passed\n";
    return 0;
}
