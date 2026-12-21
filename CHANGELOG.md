# Changelog

## Unreleased

## v0.2.2

- Improve dictionary lookup and translation: strip punctuation inside single quotes (`‘book.’`, `‘замо́к!’`), distinguish English CVC silent-e vs. doubled-consonant stems (`hoping`/`hopping`, `hoped`/`hopped`) and `-ied` verbs, handle UTF-8 BOM headers in `.hdict` packs, and clear `truncated` on final pages.
- Improve OPDS EPUB indexing: exclude `<collection>` metadata from overriding package title/author, preserve long-ID EPUB 3 refinements, select the first existing OPF rootfile, publish volume positions, disambiguate same-title downloads, and honor creator roles when `aut` is not first.
- Improve library search and sync/export: preserve nonspacing Devanagari vowel signs and internal soft hyphens in search, keep Reader's original note creation timestamp, index/export full synced highlights, and mark deleted notes when `includeDeleted` is enabled.
- Improve TTS/Supertonic & docs: emit prepared Supertonic live sentence timing before PCM, report chapter PCM limit cleanly instead of storage error, and document per-owner private voice quota overrides, Supertonic "Test and save" setup, and timing sidecar 404 behavior.

## v0.2.1

- Fix NVIDIA CUDA execution provider initialization (`RTLD_GLOBAL` symbol visibility for `Provider_GetHost`, allow lightweight scalar/shape nodes on CPU EP alongside `ort-cuda`, and set `arena_extend_strategy=kSameAsRequested` for bounded VRAM growth on shared GPUs).
- Improve OPDS EPUB metadata parsing (EPUB 3 `refines` resolution, UTF-16 container/OPF decoding, creator role priority, `/v1/opds` base mounts, and NFC Ukrainian edition labels) and preserve `readerLocator` quote context and `offsetUnit` in annotation exports.
- Link earlier synced annotations when their book is indexed. Reject duplicate passage coordinates before replacing search results.
- Keep active speech engines and voice catalogs in the same generation. Distinguish private INT8 and FP32 audio and resolve the `nova` alias to an available Holos preset.
- Preserve submitted UTF-16 positions in timing data. Reject incomplete Save Audio chapters even when only one segment is silent.
- Report startup probes by runtime, distinguish storage failures from synthesis errors and include timing files in spool usage.
- Correct mixed-voice Docker setup and document the supported annotation search opt-out, dictionary and timing flags.

## v0.2.0

First versioned server release.

- Native Debian 13 x86-64 CPU archives and Linux/amd64 container variants use the same server builds and pinned ONNX Runtime. The archives include notices and build metadata; models, voices, credentials, and writable data are supplied separately.
- The `base` variant includes the standard server. The `onnx` variant also enables operator-provisioned Contextual Stress and includes the separate local Emotion Pacing executable. Neither ships add-on models or manifests.
- Reader API v1 supports live speech and offline Save Audio jobs. Optional services include read-only OPDS access, owner-scoped reader sync, search, and dictionary lookup.
- Manual release dry runs stage workflow artifacts and verify the source revision without pushing to GHCR or publishing GitHub Release assets.

The native archives target Debian 13 system libraries, not a generic static Linux runtime. Native Windows, WSL, and Intel Arc or AMD Radeon GPU execution are outside this release's qualification.
