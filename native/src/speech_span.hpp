#pragma once

#include "frontend.hpp"
#include "holos/speech.hpp"

#include <cstddef>
#include <cstdint>

namespace holos::detail {

// Decodes a single speech span across its decoder windows and emits exact
// sentence timing before the span's first audible PCM chunk so live clients
// hold valid sentence spans before playback reaches them.
bool decode_and_emit_speech_span(
    Runtime& runtime,
    const Tensor& acoustic_tokens,
    const I64& durations,
    const I64& align,
    const F32& f0,
    const F32& energy,
    const F32& source,
    const Tensor& voice,
    bool fixed_width,
    frontend::SpanBreak brk,
    bool implicit_pauses,
    bool& emitted,
    std::uint64_t& emitted_frames,
    std::size_t u16_start,
    std::size_t u16_end,
    bool exact_u16,
    const SpeechModel::Cancel& stop,
    const SpeechModel::FloatEmit& emit,
    const SpeechModel::SpanEmit& span_emit);

} // namespace holos::detail
