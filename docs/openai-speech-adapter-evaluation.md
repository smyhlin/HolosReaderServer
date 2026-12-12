# OpenAI-Compatible Speech Adapter Evaluation (`#41`)

## Summary & Go/No-Go Verdict

**Verdict: Conditional Go (opt-in, disabled by default) for local/private deployments.**

- **Go** for exposing an opt-in `POST /v1/audio/speech` adapter (`--openai-speech-adapter` / `HOLOS_OPENAI_SPEECH_ADAPTER=1`, default OFF) covering `wav`, `pcm`, and `opus` (Ogg Opus) over the existing authenticated gateway and single-slot live synthesis runtime.
- **No-Go** for enabling the adapter by default, for advertising unimplemented codecs (`mp3`, `aac`, `flac`), or for claiming full parity with HolosReader's client-side Ukrainian normalization/abbreviation/stress preparation without a dedicated server-side raw-text preparation pass.

## Contract Subset

| Surface | Contract |
| --- | --- |
| Activation | Opt-in only: `--openai-speech-adapter` or `HOLOS_OPENAI_SPEECH_ADAPTER=1`. Default `OFF` (`POST /v1/audio/speech` returns `404 not_found` and `/v1/capabilities` omits `openaiSpeechAdapter`). |
| Authentication | Reuses the exact gateway Bearer token check (`401 unauthorized`, `WWW-Authenticate: Bearer`) before body parsing or synthesis. |
| Endpoint | `POST /v1/audio/speech` (`Content-Type: application/json`), strict field allowlist (`model`, `input`, `voice`, `response_format`, `speed`). Unknown fields return `400 invalid_openai_speech_request`. |
| Models | Explicit allowlist: `holos-tts`, `tts-1`, `tts-1-hd`, plus the active live engine's `model_id` / `recipe`. Unknown models return `400 unsupported_model`. |
| Voices | Canonical live voice (`holos-uk`) and enabled adaptive live voices. `alloy` selects the active primary live voice. `nova` selects `holos-uk-speaker43` only when that voice is in the live catalog. Look up supported formats by canonical ID in `voiceFormats`. Unknown voices return `400 unknown_voice`. |
| Formats & Media Types | `wav` (default, `audio/wav`, canonical 44-byte RIFF/WAVE mono PCM16, bounded 64 MiB cap), `pcm` (`audio/pcm`, chunked `pcm_s16le`), `opus` (`audio/ogg; codecs=opus`, chunked RFC 7845 Ogg Opus at 24/48 kHz when built with `HOLOS_OGG_OPUS`). Unsupported formats (`mp3`, `aac`, `flac`) return `400 unsupported_response_format`. |
| Bounds | `speed` in `[0.5, 2.5]` (default `1.0`); `input` validated via `checked_text(..., prepared=false)` (`maxInputCodePoints = 2000`, valid UTF-8, non-empty). |
| Concurrency & Cancellation | Shares the gateway's single live synthesis slot (`503 synthesis_busy`, `Retry-After: 1`). Client disconnect is observed via `PcmSink::cancelled()` and releases the slot immediately. |

## Raw-Input Preparation & Parity Assessment

- **Scoped to adapter only:** `POST /v1/audio/speech` calls `Engine::synthesize(input, speed, sink)` (raw text path). HolosReader's `reader-prepared-v1` path (`Engine::synthesize_prepared`), offline chapter jobs (`/v1/jobs`), Supertonic 3, and tagged `<en>` spans remain untouched.
- **Ukrainian parity boundary:** Raw adapter input runs the server's native C++ frontend (`frontend::ipa`, literal digit spelling, and optional `--stress` dictionary). It does **not** apply HolosReader's client-side Ukrainian abbreviation expansions, book-specific user stress overrides, or contextual stress disambiguation. Clients requiring full HolosReader pronunciation parity should use `reader-prepared-v1`.
- **Gemma / #36:** Not coupled to this adapter; any future digits-gated experiment remains independently gated.

## Verification Evidence

1. **CTest (add-ons OFF):** `15/15` passed (`8.11 s`), including `openai_speech_adapter_contract`.
2. **CTest (add-ons ON: `HOLOS_ENABLE_CONTEXTUAL_STRESS=ON`, `HOLOS_BUILD_OPERATOR_LOCAL_EMOTION=ON`):** `16/16` passed (`8.09 s`).
3. **Live CPU ONNX evaluation (`holos-fp32-speaker84-r4`, `ort-cpu`, 4 threads, loopback port `18419`):**
   - Default OFF: `/v1/capabilities` omits `openaiSpeechAdapter`; `POST /v1/audio/speech` -> `404`.
   - Opt-in ON: missing/wrong Bearer -> `401`; `tts-1` + `alloy` (`wav`) -> `200 audio/wav` (`83,084 B`, 24 kHz mono PCM16, 41,520 frames, RMS `2104.27`, `317.34 ms`); `holos-tts` + `holos-uk` (`pcm`, `speed=1.1`) -> `200 audio/pcm` (`79,440 B`, `304.02 ms`); `tts-1-hd` + `holos-uk` (`opus`) -> `200 audio/ogg; codecs=opus` (`6,323 B`, `OggS`, `301.79 ms`).
   - Rejections: unknown voice -> `400`, unsupported model -> `400`, `mp3` -> `400`.
   - Concurrency & cancellation: concurrent request -> `503 synthesis_busy` (`Retry-After: 1`); disconnect mid-synthesis cleanly released the live slot (subsequent `wav` -> `200`, `72,284 B`).
   - Native regression: `POST /v1/synthesize` -> `200 audio/pcm` (`103,440 B`, `446.67 ms`); `PUT /v1/jobs/<key>` -> `state=ready`, `chapter.wav` (`123,164 B`) SHA-256 verified.
