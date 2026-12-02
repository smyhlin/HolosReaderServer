# Ukrainian Pronunciation Comparison Harness & CC0 Listening Pack

This document describes the repeatable Ukrainian pronunciation comparison harness (`native/tools/uk_pronunciation_harness.py`) and native probe (`holos_pronunciation_probe`) covering:

- **HolosReader #228 & HolosReaderServer #37**: Cross-pipeline comparison over the shared `uk-pronunciation-corpus-v1` fixture (`native/tests/fixtures/uk-pronunciation-corpus-v1.json`) across paragraph context, inflection, stress contrasts, numbers/dates, abbreviations, mixed scripts, apostrophes, combining acute, F0/F3 codes, and fallback behavior.
- **HolosReaderServer #36**: Gemma-3-270M INT8 verbalizer vs Reader deterministic rules (`uk-reader-stress-v3`).
- **HolosReaderServer #42**: Qualification listening pack for CC0 Holos voices (`Morkon/holos-voices-uk-cc0` pinned at `0cb7c4ede75a251b2983d5848ed6b51f128c78a1`).

## Design Invariants

1. **Full Run Fingerprinting**: Every report records common input SHA-256, corpus revision/SHA-256, normalizer revision (`reader-prepared-v1` / `uk-reader-stress-v3`), model ID and quantization (`holos-fp32`, `holos-int8`, `supertonic-3`, `uk-contextual-stress-fp32-v1`, `gemma-3-270m-uk-verbalizer-int8`), lexicon provenance, and preprocessing mode (`reader-prepared-v1` vs `raw`).
2. **Text vs Audio Separation**: Normalized text, IPA phonemization, span planning, and contextual stress decisions are recorded in `text_stage` strictly separately from rendered PCM16 audio hashes, loudness stats, latency, and peak RSS in `audio_stage`.
3. **Honest Missing-Asset Provenance**: If Gemma-3-270M INT8 assets are absent locally, the harness records exact upstream provenance (`skypro1111/gemma-3-270m-uk-verbalizer` / `Karnemorkon/holos-tts-core@1a5808fc`) and evaluates what Reader deterministic rules already resolve without fabricating model metrics.
4. **Zero Fabricated Listener Votes**: Listening packs emit `vote_count: 0`, `human_votes: []`, a sealed `blind_key.json`, and an empty `ballot_template.json` + `RUBRIC.md`. Prior human confirmation of `"веселка"` applies strictly to that single original Supertonic sample.

## Usage

### Offline Contract Check (CTest, no weights required)

```sh
ctest --test-dir build/native -R uk_pronunciation_harness_contract --output-on-failure
```

### Live Pronunciation Comparison (Holos FP32, Holos INT8, Supertonic 3, Contextual Stress FP32)

```sh
python3 -B native/tools/uk_pronunciation_harness.py compare \
  --corpus native/tests/fixtures/uk-pronunciation-corpus-v1.json \
  --probe-bin build/native/holos_pronunciation_probe \
  --ort-library /path/to/libonnxruntime.so \
  --holos-fp32-assets /path/to/holos-fp32 \
  --holos-int8-assets /path/to/holos-int8 \
  --supertonic-assets /path/to/supertonic-3 \
  --contextual-stress-manifest /path/to/contextual-stress-manifest.json \
  --output-dir /tmp/uk-pronunciation-run
```

### CC0 Holos Presets Blind A/B Listening Pack (`#42`)

```sh
python3 -B native/tools/uk_pronunciation_harness.py cc0-pack \
  --cc0-dir /path/to/holos-voices-uk-cc0-0cb7c4e \
  --holos-assets /path/to/holos-fp32 \
  --ort-library /path/to/libonnxruntime.so \
  --probe-bin build/native/holos_pronunciation_probe \
  --seed 20261202 \
  --target-rms-dbfs -18.0 \
  --output-dir /tmp/cc0-listening-pack
```
