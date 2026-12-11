# Opt-in server FlashSR profile

FlashSR is opt-in and does not replace the default 24 kHz HolosTTS or 44.1 kHz Supertonic descriptors. The standalone FP32 CPU example below covers prepared HolosTTS Speaker 84 and a separately advertised [adaptive pair](#adaptive-48-khz-pair). Deployments can offer additional Holos presets and a mixed 48 kHz Holos/Supertonic catalog; only Holos audio is processed by FlashSR in that catalog. See [operations](operations.md#optional-narration-profiles) and negotiate the exact capability and recipe for each operation. The legacy static stress table is incompatible with FlashSR.

## Operator setup

Stage the [pinned FlashSR model](https://huggingface.co/YatharthS/FlashSR/blob/3e19cc92e655c2e0661e6268efdade60f42fd0b8/onnx/model.onnx) as `flashsr.onnx` in the verified HolosTTS asset directory. It must be 498,624 bytes with SHA-256 `e255c76b227f16f7f392cc43677c38bd2c5aa129f042a2ba3eb03fb29e470c7a`. The gateway rechecks the bytes, initializes the pinned native CPU ONNX Runtime session, and verifies synthetic speech end to end on each enabled operation at startup. Activate with `--flashsr` or `HOLOS_FLASHSR=1`. Supply normal authentication and `HOLOS_OFFLINE=1` if offline rendering is needed. Reader does not download model weights for this server profile. See [precision and asset notes](addon-parity-qualification.md).

## Capability and use

Authenticated `GET /v1/capabilities` optionally adds `audioAddons`. Use the returned recipes; the examples below show the default HolosTTS FP32 CPU profiles.

```json
{
  "version": 1,
  "live": [
    {
      "addons": ["flashsr"],
      "voice": "holos-uk",
      "recipe": "holos-fp32-speaker84-flashsr-pcm16-r3",
      "model": "holos-tts",
      "backend": "ort-cpu",
      "sampleRate": 48000,
      "channels": 1,
      "format": "pcm_s16le",
      "textModes": ["reader-prepared-v1"]
    }
  ],
  "offline": []
}
```

An enabled, verified offline worker puts the same descriptor in `offline`. An empty array means unavailable for that operation. Reader validates the supported version, exact option set, effective recipe and PCM contract before sending any text. An absent profile is not permission to substitute dry local or remote processing, choose a different voice, or resend raw text.

For live, send `POST /v1/synthesize` with the usual prepared `text`, `textMode` and optional `speed`, plus explicit version and options:

```json
{
  "audioAddonVersion": 1,
  "audioAddons": ["flashsr"],
  "textMode": "reader-prepared-v1",
  "voice": "holos-uk",
  "recipe": "holos-fp32-speaker84-flashsr-pcm16-r3",
  "text": "Це вже підготовлений фрагмент.",
  "speed": 1.1
}
```

The successful response sends `X-Holos-Audio-Addons: flashsr`, `X-Holos-Voice: holos-uk`, `X-Holos-Sample-Rate: 48000`, and the exact recipe and existing prepared PCM headers. Verify them before playback.

For Save Audio, use keyed `PUT /v1/jobs/{key}` with the existing `chapters`/block schema. In `config` send `audioAddonVersion: 1`, `audioAddons: ["flashsr"]`, the prepared `textMode`, the advertised offline `recipe` and `speed`; ordinary text and string segments are supported. The keyed submission and status both echo the options and `sampleRate: 48000` along with the exact request digest, effective recipe and prepared text mode. Whole-body retry identity remains exact. Validate and cache the same authenticated WAV/index/ready triplet, original IDs, option recipe, speed and source/preparation identity. Output sample counts and cache headers are in the 48 kHz domain, with exactly 12,480 pause frames after each original block. Resource limits remain byte-based; 48 kHz is 345.6 MB/hour of mono PCM16.

Unsupported option/set/voice returns `422 audio_addon_unavailable`. A request for adaptive FlashSR without the negotiated paired catalog also returns that error. An incorrect recipe returns `412 recipe_changed`. Missing prepared mode returns `422 unsupported_text_mode`. Unkeyed Save calls, malformed requests and mixing segment-object routing with this profile are not supported. No processing option silently disappears on failure.

## Adaptive 48 kHz pair

Enable both `--adaptive-voices` and `--flashsr` with both verified HolosTTS embeddings and the pinned FlashSR asset. This neither changes the default dry 24 kHz adaptive catalog nor adds a second item to the standalone `audioAddons` profile. Both enhanced voices must pass startup synthesis on each advertised operation. The native gateway verifies that the complete 48 kHz catalog matches the existing dry voice/model/backend set and that live/offline identifiers agree whenever both tracks are enabled.

The optional `adaptiveVoices.audioAddons` array adds one object for this combination: `addons: ["flashsr"]`, separate `live` and `offline` descriptor arrays, and its own aggregate `offlineRecipe` when Save is supported. Voice IDs and PCM are stable:

| Voice ID | Per-voice FlashSR recipe |
| --- | --- |
| `holos-uk` | `holos-fp32-speaker84-flashsr-pcm16-r3` |
| `holos-uk-speaker43` | `holos-fp32-speaker43-flashsr-pcm16-r3` |

Every combined descriptor requires prepared text and 48,000 Hz mono `pcm_s16le`, with the same HolosTTS FP32 CPU provider. Do not build a pair from a mixture of dry, standalone-FlashSR and combined descriptors. For live, send the explicit FlashSR fields above plus `adaptiveVoiceVersion: 1` and the exact combined `voice`/per-voice `recipe` pair. The same voice, recipe, option, prepared mode and PCM response headers are mandatory. The alternate voice is not available in the standalone FlashSR request shape.

For keyed Save, include `adaptiveVoiceVersion: 1`, `audioAddonVersion: 1`, `audioAddons: ["flashsr"]`, prepared `textMode`, `speed` and the **combined** aggregate `recipe` in `config`. Each block uses ordered `segments: [{"text":"…","voice":"…","recipe":"…"}]`, as in the [adaptive extension](adaptive-voice-parity.md). No dry recipes, unassigned segment strings or mixed rates are accepted. The submission and poll receipts include both version fields, options, `sampleRate: 48000`, the combined recipe, exact request digest, prepared mode and `voicePlanSha256` calculated over effective 48 kHz recipes. Use the combined recipe and plan digest to keep the cache distinct from standalone FlashSR or adaptive dry. Same bytes retry exactly; any changed body conflicts under the original key.

Run the isolated paired assessment with `python3 -B native/tests/adaptive_flashsr_http.py SERVER ASSET_DIR ORT_LIBRARY OUTPUT_DIR`. It exercises the real two-voice model and verifies byte-comparable live/Saved output, exact route identities, wet quality/duration checks for both presets, unchanged dry and primary FlashSR output, retry, incorrect pairings, WAV/index/ready markers and the existing block pause. This checkpoint is not a physical Reader validation or deployment.

## DSP and verification

The shared live/offline native stream keeps a bounded one-second 24 kHz source window plus up to 32 ms surrounding context on each side. It uses the Reader's sinc anti-aliasing to 16 kHz, pinned 16→48 kHz inference with 512 input samples of model context, DC removal and RMS/peak bounds, 25% wet mixing and 8 ms dry-anchored edges at joins. The output is duration-exact 48 kHz mono PCM16. For true or very low signal windows (no sample above the declared 16 kHz threshold), linear upsampling is an explicit algorithm case. Short voiced windows get padding. A failed or invalid inference on an eligible window is not a dry fallback: a live stream fails or terminates without successful framing; an offline chapter is not published. Live and Save use the same adapter per segment.

For two synthetic voiced inputs (8,321 and 77,321 source frames, irregularly chunked), the native stream was compared with the actual Reader Kotlin stream and unchanged Reader DSP methods, with only the inference bridge pointed to the same pinned native graph. Both matched byte for byte (0 LSB drift), including multi-window joins. This is not a claim of physical Android qualification, user-book pronunciation or zero added latency. Isolated TLS qualification also exercises exact legacy PCM, actual wet difference, duration, achieved rates and receipts, byte-identical saved segments against independent live controls, chapter indices and silence, rejection and retry, and client cancellation:

```sh
python3 -B native/tests/flashsr_http.py SERVER ASSET_DIR ORT_LIBRARY OUTPUT_DIR
```
