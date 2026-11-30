# Adaptive voices for Remote TTS and Save Audio

Server checkpoint for [HolosReader #142](https://github.com/smyhlin/HolosReader/issues/142). The gateway adds an opt-in prepared-only, same-rate voice catalog to API v1. Reader owns role classification, the role-to-voice map and linguistic preprocessing. The server does not infer roles. A client must negotiate this extension and keep one immutable assignment across playback and Save Audio.

## Enable the optional two-preset catalog

Stage the [pinned upstream HolosTTS assets](https://huggingface.co/patriotyk/HolosTTS/tree/5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f) with `python3 native/tools/provision_models.py --adaptive-voices /path/to/new-assets`. Provisioning verifies the entire original voice bundle, then the individual little-endian FP32 embeddings. The native server verifies them again before use. Python is only a provisioning/test dependency.

Start the C++ server with `--adaptive-voices` (or `HOLOS_ADAPTIVE_VOICES=1`) and the provisioned assets. The first allowlist consists of these two upstream presets, both Ukrainian mono PCM16 at 24,000 Hz:

| API voice | Upstream preset | Effective recipe |
| --- | --- | --- |
| `holos-uk` (legacy default) | `Speaker_84` | `holos-fp32-speaker84-r2` |
| `holos-uk-speaker43` | `Speaker_43` | `holos-fp32-speaker43-r2` |

The option requires the native HolosTTS FP32 CPU or [Triton CUDA](triton-native.md) backend with the built-in stress dictionary disabled. The table shows CPU recipes. Discover the CUDA recipes through capabilities. The two embeddings share the same live graph sessions and, if enabled, a second shared set for the offline worker. Both presets must successfully produce non-silent output on each enabled operation at startup. Missing/corrupt assets or unsupported model/backend settings reject the opt-in rather than silently falling back to one voice. Without the option, normal single-voice behavior and recipes are unchanged.

To serve all 27 presets in the same pinned HolosTTS model, provision with `python3 native/tools/provision_models.py --all-voices /path/to/new-assets` and start with `--all-holos-voices` or `HOLOS_ALL_VOICES=1`. Every preset has a fixed 256-value embedding verified by SHA-256. All presets share the existing graph sessions. With FlashSR enabled, the server offers every preset in the compatible 48 kHz catalog. The primary remains `holos-uk` and presets use the `holos-uk-speaker<number>` identifiers. The named preset uses `holos-uk-haska`. Model assets stay outside the container image.

The full preset profile uses longer prepared phrases bounded by speech speed. It keeps Ukrainian initials with the following word and preserves sentence endings inside closing quotation marks. If a phrase would exceed model capacity, it shortens the phrase before emitting its audio. Revised recipe IDs keep existing cache and retry identities distinct.

## Negotiation and live playback

`GET /v1/capabilities` optionally adds `adaptiveVoices` with integer `version: 1`, `live` and `offline` descriptor arrays, and `offlineRecipe` only when offline adaptation is available. Descriptors include ASCII IDs `voice`, `recipe`, `model` and `backend`, plus `sampleRate`, `channels`, `format` and `textModes` as in [Reader API v1](reader-api-v1.md). An empty operation array is unavailable. In this checkpoint both presets are HolosTTS (`model: holos-tts`, `backend: ort-cpu`), prepared mode is mandatory, and all advertised pairs on a track share one PCM profile. Mixed-rate and mixed-model combinations are not implemented. The original `live` and `offline` descriptors are unchanged.

For an adaptive live segment use `POST /v1/synthesize`:

```json
{
  "adaptiveVoiceVersion": 1,
  "textMode": "reader-prepared-v1",
  "text": "Це вже підготовлений сегмент.",
  "voice": "holos-uk-speaker43",
  "recipe": "holos-fp32-speaker43-r2",
  "speed": 1.1
}
```

Send one ordered, fully prepared segment per call, retaining the source block ID and active playback generation in Reader. The successful response gives the existing PCM and prepared mode headers, the effective `X-Holos-Recipe`, and `X-Holos-Voice`. Verify both identities and PCM profile before consuming audio. Stop/seek invalidates pending segment requests. Unsupported version/preset gives `422 adaptive_voice_unavailable`, missing/unsupported preparation gives `422 unsupported_text_mode`, and known voice with a stale recipe gives `412 recipe_changed`. Malformed IDs/shape give `400`. A client with an unrecognized or missing extension must not send adaptive book text or fall back silently.

## Adaptive Save Audio

Use the same keyed batch job route and limits as single voice. In `config` include `adaptiveVoiceVersion: 1`, `textMode: "reader-prepared-v1"`, `recipe` set to the advertised aggregate `adaptiveVoices.offlineRecipe`, and `speed`. Each block must use an ordered `segments` array of objects `{"text":"…","voice":"…","recipe":"…"}`; legacy string segments, `text` blocks, and unkeyed POST are not accepted in adaptive mode. Every preset discriminant must resolve to an allowlisted, exact prepared voice/recipe pair before admission. The worker keeps those resolved presets for the job lifetime. If any segment fails or produces no speech, that chapter is not published; a partial chapter never masquerades as another voice.

The `offlineRecipe` is an `adaptive-v1-` prefixed SHA-256 over the versioned, ordered compatible catalog and is distinct from all single-voice recipes. Both the submission receipt and status echo it alongside the existing request digest and prepared mode, plus `adaptiveVoiceVersion: 1` and `voicePlanSha256`. The plan digest is lower-case hexadecimal SHA-256 over the following **ASCII bytes**, preserving order:

- The header `holos-adaptive-voice-plan-v1\n`.
- One line per segment: `<chapterId>\t<blockId>\t<zeroBasedSegmentIndex>\t<voice>\t<voiceRecipe>\n`.
- Integers are canonical nonnegative decimal without padding. Identifiers are nonempty, at most 96 characters, and use only `[a-z0-9._-]`; LF and TAB are literal single bytes.

Example vector: chapter 3, block 2 with 84/43/84 in that order, and block 7 with 43, using the IDs and recipes in the table, yields `0eecc9d83d504967464f0a112a772f732c97ccd091f898880337a339f9328f8f`. The plan digest omits text and is **not** a substitute for `requestSha256` over the entire exact submitted body. Check both and the exact recipes; reuse the same body bytes for safe retry. A changed body, even with the same plan hash, conflicts at an existing key. For cache identity keep the origin, source content and coordinates, requested speed, output rate, Reader preprocessing identity, effective recipe and verified plan digest. Single-voice cache identity is unchanged.

The WAV/index/ready format is unchanged: original block IDs, all ordered segment frames in the common PCM domain, and one 260 ms pause after the last segment of each block. Verify all three download checksums and existing index semantics before publication. The offline worker never performs a silent voice substitution.

## Isolated qualification and limits

Run `python3 -B native/tests/adaptive_http.py SERVER ASSET_DIR ORT_LIBRARY OUTPUT_DIR`. The test exercises the real two-preset FP32 model behind trusted numeric HTTPS, identical synthetic content across A/B/A and an additional original block, per-voice live receipts, artifact integrity, sample order and pauses, wrong recipe/voice/version, exact Retry, live/offline cancellation, and failure without partial publication. Run `native/tests/offline_http.py` separately to preserve the legacy profile. Human listening, Reader cache/UI acceptance and real device playback/seek still require independent validation before rollout. Contextual Stress, Emotion Pacing and cross-model/rate adaptive comparisons are not advertised. The independently advertised [FlashSR adaptive pair](flashsr-profile.md#adaptive-48-khz-pair) uses the same two verified presets and its own 48 kHz recipes/cache identity.
