# Research only: deterministic server Emotion Pacing for a prepared block

This is a proposed qualification target for HolosReader #142, not an available endpoint or a wire commitment. No model, runtime, Reader path, or server capability is changed here.

## Why the current routes cannot promise parity

Reader sends each prepared live segment in its own request and labels PCM with an original block ID. Native live holds one synthesis slot and sends raw mono PCM; proxy re-chunking makes HTTP chunk boundaries unusable as voice/segment receipts. On Save, the native job already keeps ordered blocks and segments, but may serve one completed chapter before the rest of the generation is ready. The current native Holos renderer also inserts its own fixed gaps after spans from punctuation, hard length splits, or paragraph breaks. None of these gaps is automatically a Reader-declared sentence boundary.

Reader local adaptive playback consumes one opportunistic, asynchronously prefetched decision for the *original paragraph*. Its local adaptive Save can classify each role segment separately and synchronously. A real pinned F16 source and native publisher 8-bit graph both gave at least one different role decision from the block in 4 of 6 synthetic blocks. Equality of 18 sampled classifier decisions across precisions does not make these two scopes equivalent.

## Smallest sound scope

Use one opt-in, authenticated, prepared-only **logical-block** live request. It contains ordered Reader-final text segments and exact compatible voice/recipe pairs, original chapter and block IDs, and versioned boundary metadata. No original/raw text, private stress rules, classifier labels or logits travel on the wire. Freeze role assignment, normalization, authored/custom stress and sentence boundaries on Reader before submitting. Keep existing per-segment caps and add a bounded logical-block aggregate: initial proposal ≤8 segments and ≤16,384 UTF-8 bytes for the full live JSON; enforce the same segment and block limits per Save block. Reject over-budget blocks for this profile rather than quietly reclassifying fragments. Existing dry/adaptive/FlashSR routes keep their current limits and shapes.

For inference, join the exact prepared strings in order with one ASCII space, without case, punctuation or stress rewriting. Classify once with the pinned tokenizer/graph, with a cap of 128 tokens including the begin/end special tokens. Overlength is rejected, not silently truncated. Apply the same decision to all role segments and to corresponding Save output. Start qualification on same-rate 24 kHz HolosTTS only. FlashSR, different model/rate pairings, and further add-ons would need independent composition qualification.

Use explicit integer `baseSpeedMilli` in 500…2500 for the opt-in profile. Derive `effectiveSpeedMilli = clamp(floor((baseSpeedMilli × multiplierMilli + 500) / 1000), 500, 2500)`. At 1.150× base, Sadness yields 1.070× and Joy yields 1.196×. Verify exact integer decisions and pass the effective speed to model synthesis, not resampling. Classifier Neutral is a legitimate completed decision, not a substitute for a timeout, cancellation, unsupported recipe or failed inference.

Reader explicitly marks **intra-block semantic sentence** boundaries. Do not insert a pause merely because of a role transition, size split or transport chunk; do not infer a boundary from punctuation appended by preparation. For this mode, disable the conflicting native generic span pause and add the chosen inter-sentence pause only at the declared boundaries, in exact output-rate frames. Keep the independent established block pause unaffected and never add the new sentence pause again at the block end. Test long sentences split by byte cap and a coincident role change before claiming timing parity.

## Proposed authenticated receipt identities

All SHA-256 receipts use lowercase hex on the wire; the canonical preimages below use raw 32-byte digests, unsigned big-endian integers, and length-prefixed UTF-8 strings (unsigned 32-bit byte count followed by exact bytes). The domain prefix is literal ASCII with final LF. No implicit Unicode normalization, delimiters within text, or floating decimal serialization enter these preimages.

1. **`blockInputSha256`**: prefix `holos-emotion-block-input-v1\n`; chapter ID, block ID and base speed milli, each u32; length-prefixed prepared mode, preparation revision and option profile recipe; u32 segment count; for each ordered segment, length-prefixed exact text, voice and effective voice recipe, and a u8 boundary kind (continuation=0, intra-block semantic sentence end=1). The last segment must be continuation for this field because block-end pause is handled separately. The option recipe must bind exact graph, tokenizer, policy and supported output PCM profiles.
2. **`joinedTextSha256`**: SHA-256 of the exact ASCII-space-joined text given to the tokenizer. **`blockDecisionSha256`**: prefix `holos-emotion-block-decision-v1\n`; raw block-input digest, raw joined-text digest, then u32 effective speed milli, u32 inter-sentence pause milliseconds, u32 output sample rate. Classifier labels and logits are not receipts.
3. **`pacingInputPlanSha256`** and **`pacingPlanSha256`**: respectively prefix `holos-emotion-plan-input-v1\n` or `holos-emotion-plan-decisions-v1\n`; u32 original block count, then chapter ID, block ID and the respective raw block-input or decision digest for every block in immutable request order. Keep the independent SHA-256 over exact request bytes and effective option/recipe and voice identities. Existing Retry returns the original keyed generation, not recomputed decisions.

Live receives version, exact option recipe, PCM, request/body and block/decision identities, and authenticated decision fields before first PCM. Reader verifies against its frozen block. One continuous same-rate PCM response remains mapped to that source block; native orders the role segments. Closing it on stop/seek cancels subsequent work, and Reader drops stale generation callbacks. This preserves existing block highlighting, not an unimplemented role-level frame cursor. If role progress is required, agree on typed application-level framing or a separate preplan request first, rather than misuse HTTP chunk boundaries. Digest binding uses verified TLS; no extra signing key is proposed.

Save 202 can only echo exact request digest, option/voice identity and the input plan digest. It cannot claim unevaluated decisions. Terminal READY must supply bounded per-block effective decision metadata and a recomputable pacing-plan digest before any target artifact is published locally. Initial paired profile should wait for whole-generation READY rather than reuse progressive publication without a decision receipt. Keep artifact hashes, original IDs, WAV index and cache identity including pacing-plan digest, prep revision, effective recipe and exact input identity. An unchanged Retry reuses all of it; changed input conflicts.

## Scheduling and qualification

Classify the current block before audio. At most one next speakable block may be prefetched inside the same authorized origin and active playback generation, once reading the current stream no longer occupies the native live synthesis slot. A slow classifier produces explicit waiting or bounded failure, not race-dependent pacing. Cancel waiting/prefetch on seek or endpoint change. Native classifier execution need not be interruptible inside one bounded ORT call, but no stale decision or PCM may publish after cancellation; measure worst observed blocking and first PCM on the pinned runtime.

Before any profile is advertised, test true prepared joins with punctuation, stress and dates; cover each claimed label plus near-threshold Neutral; vary role count, causal block/role differences and forced segments; inject classification delay and failure; verify options, PCM identities, exact pause frames and matching Play/Save; stale recipe/changed-byte Retry; no-network cached seek; same-origin and cancellation; no legacy behavior change. A prepared classifier may differ from current local raw-paragraph or role predictions. Describe that precisely; do not call it exact local behavior or substitute INT8 or default timing silently.

## Isolated wire draft, not an advertised capability

The first prototype is an opt-in native command-line harness, not HTTP. It intentionally does not modify the gateway's accepted routes, capabilities or installed binaries. Wire names below are the next review boundary, not a description of production.


Separate live endpoint proposed: `POST /v1/synthesize-prepared-block` with normal authentication and exact UTF-8 JSON bytes. Names are reserved for the isolated prototype; legacy `/v1/synthesize` does not accept this mode. Illustrative JSON (identities abbreviated):

```json
{
  "emotionPreparedBlockVersion": 1,
  "textMode": "reader-prepared-v1",
  "preparationRevision": "reader-prep-v3",
  "emotionRecipe": "emotion-block-f16-v1-…",
  "baseSpeedMilli": 1150,
  "chapter": 0,
  "block": 7,
  "segments": [
    {"text": "Було дуже страшно.", "voice": "A", "recipe": "voice-A-…", "sentenceEnd": true},
    {"text": "Але він відчинив двері.", "voice": "B", "recipe": "voice-B-…", "sentenceEnd": false}
  ]
}
```

Validate the exact prepared bytes without rewriting them. Allowlisted voice IDs/recipes must be compatible with the same native Holos model and 24,000 Hz mono signed PCM16. The single option identity is `emotion-pacing-f16-block-v1`; no FlashSR or other combinations. Reject unknown keys, invalid integer ranges, invalid prepared text, stale recipes, rate mismatches and a final `sentenceEnd: true`. The illustrative Reader preparation revision above is not an agreed constant.

Before first PCM return `X-Holos-Request-SHA256`, `X-Holos-Emotion-Recipe`, `X-Holos-Emotion-Version: 1`, `X-Holos-Emotion-Block-Input-SHA256`, `X-Holos-Emotion-Joined-Text-SHA256`, `X-Holos-Emotion-Block-Decision-SHA256`, `X-Holos-Emotion-Speed-Milli`, `X-Holos-Emotion-Sentence-Pause-MS` and the existing PCM/text-mode headers. Classification failures are explicit non-2xx before any PCM; a synthesis failure after headers means a truncated stream, not a successful dry rendition. Neither log the text nor resend it on another origin.

For keyed Save reuse the authenticated job family. Add `emotionPreparedBlockVersion`, `emotionRecipe`, `preparationRevision`, `baseSpeedMilli` to the opt-in configuration (no float speed for this mode). Each original block has ordered segments with the live fields including `sentenceEnd`. Require and independently recompute `pacingInputPlanSha256`. Initial 202 echoes it plus exact `requestSha256`, selected version/recipe and PCM; no decisions yet. READY withholds downloads until every decision is complete, then returns ordered `emotionBlockDecisions` and `pacingPlanSha256`, with artifact hashes and `finalReceiptSha256`. Bound an initial-generation plan to 64 decisions in order (no hidden truncation or pagination); additionally require a bounded actual serialized Ready response under the Reader status-body limit before coupling live wire. Each decision is original chapter/block, input SHA, joined text SHA, effective speed milli, sentence pause ms and decision SHA. An exact keyed Retry returns existing state; changed bytes under the same key conflict, including semantically equal JSON. Never redo classification as part of an exact accepted Retry.

`finalReceiptSha256` uses `holos-emotion-final-receipt-v1\n`, then raw request, input-plan and pacing-plan digests, a u32 artifact count, then ordered 32-byte artifact receipt digests. The command-line harness binds the WAV digest then its index digest for the same synthetic single chapter. A gateway implementation must define a per-chapter artifact receipt ID/order that binds original chapter, sample rate and both digests for each chapter; do not ship a partially protected multi-chapter flow.

One warm classifier session, one executing inference shared by Play/Save and at most one background worker waiting for it. Live may return a retryable busy response; it doesn't queue unboundedly. The isolated per-decision limit is 2 s. Check cancellation/deadline before and after each inference and before PCM/publication. Try ORT termination, but do not claim every executing CPU kernel stops immediately. Do not fetch a model on a request. No default or dry fallback.

Measured on the current isolated test host without dropping filesystem cache: process-cold F16 ORT session load 1.878 s, first 19-token inference 131.5 ms, warm 19-token median/max 122.1/129.5 ms (n=6), warm 128-token median/max 667.2/679.7 ms (n=7). Peak RSS 2,521,248 KiB (~2.40 GiB) for a low-priority single-thread CPU process; host available memory dropped from 7,875,132 to 5,648,352 KiB. No disk-cold or first-PCM/coexistence guarantee follows.

## Verified standalone native checkpoint

Configure `HOLOS_BUILD_EMOTION_RESEARCH=ON` only in a separate build tree, then build `holos_emotion_block_probe`. It takes the exact pinned F16 ONNX, the pinned original tokenizer, ORT library, verified Holos assets directory, and an unused disposable output directory. This target is not installed. Its synthetic invocation opens no sockets and advertises nothing.

On the measured isolated test host, the native CPU/F16 classifier plus actual FP32 Holos Speaker84 and Speaker43 produced identical 24 kHz Play and Save PCM for two prepared logical blocks (five ordered role segments). The selected speeds were 1.219× and 1.196× from 1.15× base. Semantic pauses were 3,120 and 3,840 frames; an independent WAV/index verifier checked the separate 6,240-frame block breaks, excerpt PCM hashes and final receipt digest. The bounded queue/cancel/deadline test took ~21 ms; first PCM was 683–717 ms including 183–208 ms classification, with classifier verification/load 4.71 s and peak combined process RSS ~2.45 GiB. Failure controls rejected over-budget tokens, raw digits, stale voice/option recipes and misleading terminal sentence flags. Exact keyed acceptance was exercised in the synthetic harness, not against durable HTTP jobs. The ordinary native regression suite was 6/6, without new flags/capabilities in the ordinary binary. No release, phone or live deployment is implied.

## Guarded gateway experiment

An experimental test binary, `holos_emotion_lab_server`, can be built in the same research build. It is never installed, does not add capability fields to ordinary `/v1/capabilities`, and requires an explicit exact F16 graph/tokenizer pair, authenticated token file, ordinary prepared Holos CPU voices, offline enabled, and numeric loopback. No production listener, change to `/healthz` payload, remote download, or plaintext/private-LAN opt-in is part of this experiment. The HTTPS smoke uses a separate verified loopback relay with an ephemeral CA, exact IP SAN, no debug credentials in receipts, and denies outbound native sockets.

After explicit startup, authenticated `GET /v1/experiments/emotion` returns version plus exact recipe, PCM and ordered accepted voice descriptors. Explicit live playback and keyed Save follow the JSON above; Save places the required `pacingInputPlanSha256` inside `config`. This experiment bounds each job to 64 blocks across at most 16 chapters and 2 MiB of JSON; live JSON is at most 16,384 bytes, each segment remains at most 2,000 Unicode code points, and each joined block at most 128 tokenizer IDs including specials. Unknown keys, duplicate JSON keys, invalid recipes, raw literal digits and incompatible modes fail before evaluation. No Emotion + FlashSR mix is negotiated. Actual READY JSON cannot exceed Reader's 65,536-byte limit.

Terminal READY includes `emotionChapterReceipts` in exact request chapter order. Each element is `{chapter, sampleRate, artifacts: [{name, bytes, sha256}, …], receiptSha256}`. The artifact order is `chapter.wav`, `chapter.wav.idx`, `chapter.wav.ready`. Its receipt SHA preimage is `holos-emotion-chapter-artifact-v1\n` then u32 chapter ID, u32 sample rate, u32 artifact count, then each artifact name as a length-prefixed UTF-8 string, u32 byte size, and raw SHA-256. Only those per-chapter raw receipt digests go into the final aggregate receipt. Until the complete decision and artifact transcripts are ready, all paced downloads return unavailable; any canceled or failed chapter invalidates the whole paced generation. The ordinary engine/job paths retain their existing progressive chapter behavior.

### Guarded HTTPS receipt

The bounded `native/tests/emotion_lab_http.py` experiment exercised real trusted loopback TLS, two prepared chapters and two native presets. It independently re-derived the exact request, input, joined-text, decisions, chapter and final artifact receipts; actual first two PCM bytes arrived after 704.9 and 750.6 ms. The receiver aborted a longer stream, saw 10 bounded busy responses while the active slot cleared, then received an unchanged next full PCM response; 3.02 s includes receipt of that full next response, not just cancellation. An exact repeat key/body returned 202 before and after READY; changed exact bytes returned 409; a real second chapter synthesis failure and DELETE exposed no partial chapter. The same enabled binary also passed the ordinary raw (synthetic fixture only), prepared dry, adaptive dry, standalone FlashSR and adaptive FlashSR live routes without pacing headers. Ordinary CTest passed 6/6 with no default advertised or installed feature. Runtime effects outside the disposable laboratory remain unqualified.

The fixture's canonical JSON vectors are research artifacts, not deployment config. The reproducibility test creates fresh secret/token/CA and job IDs, never places those in the portable vector, and includes only synthetic prepared text and redacted metadata.
