# Native Ukrainian frontend

The native server builds `native/src/frontend.cpp` and links ICU4C `uc` and `i18n`. On Debian, `libicu-dev` provides build dependencies; production only needs the ICU shared libraries. No Python, external subprocess, network connection, or user text file is used at runtime.

- `ipa` takes UTF-8 from the already validated JSON request and implements the pinned IPA algorithm's normal mode (`check_accent=False`). Unknown phonemes are dropped during upstream-compatible character tokenization; this does not implement number verbalization, another language's G2P, or contextual stress.
- `speech_spans` limits each synthesized span to 100 Unicode scalar values, preferring a paragraph, sentence, or word boundary. A single CRLF is a single newline; double newlines divide paragraphs. The ONNX runner should still validate tensor dimensions separately.
- `contains_ukrainian` skips purely non-Ukrainian spans as in the earlier prototype. `encode_with_boundaries` adds model token zero to both ends and uses IDs from the pinned manifest.
- `StressDictionary` optionally loads unambiguous accents at startup. Normalize source text and insert only case-aware known accents, preserving inline accents and blocked/homograph words. The Git repository should not contain either the original or the prepared dictionary data.
- Provision optional stress data on a staging host only: require Python 3.11+ and `marisa-trie==1.3.1`, then run `python native/tools/provision_stress.py ./models/stress.trie ./models/onnx/stress.native.tsv`. The pinned original dictionary and its MIT notice must be obtained separately and the notice must accompany the derivative table. The converter verifies the source SHA-256 and writes output atomically without overwriting. It produced 2,875,940 rows; SHA-256 `576a94a599f826b022d45c257e6e43ca779dbe1655e25f2c9709d85f5228010d`. The server verifies this digest before loading it with `--stress`.
- If optional stress data is not provisioned, the only pronunciation adjustment is from inline accent marks. There is no contextual stress, Emotion Pacing, or Android feature parity.

## Reader parity and literal digits

HolosTTS uses the same native speech frontend for live PCM and offline chapters. Reader owns linguistic number and date expansion, contextual inflection and punctuation normalization for Reader-originated text. Apply its UkrainianTextNormalizer once per source block before request segmentation for both Remote TTS and Save Audio. Preserve original block IDs and split at linguistic boundaries where possible. The server owns model spans, IPA, tokenizer and model-derived duration, pitch and energy. Optional dictionary stress is operator-controlled. Keep stress ownership explicit if the client starts sending stress annotations.

The previous server dropped literal digits because the pinned model vocabulary contains no digits, and numeric-only spans failed the Ukrainian-letter eligibility check. The HolosTTS r2 recipe spells any remaining Unicode decimal digits individually before model segmentation. This fallback leaves already-verbalized input and punctuation intact. It does not infer a cardinal number, date, decimal quantity, or context-dependent reading. Both live and offline use the same fallback. Supertonic 3 is unaffected.

Native HolosTTS splits at sentence endings, paragraph breaks and a 100-code-point cap, and can add 100 ms between model spans. Save Audio adds another 260 ms per source block after its last segment. Client request cuts also restart the server model context. Keep punctuation with the preceding phrase, avoid arbitrary cuts inside a word or number, and avoid parallel client and server insertion of the same pause. Production model pitch and energy come from its prosody graph. The OnePlus report still needs real-device listening and side-by-side comparison with the Reader preprocessing applied. There is no server Emotion Pacing or contextual ONNX stress runtime at this checkpoint.

### Synthetic regression evidence

With the pinned real HolosTTS CPU assets, bare `12` changed from HTTP 422 to 48,480 PCM bytes. The synthetic mixed date and count `Дата — 04.05.2024. Було 12 яблук?` changed from 106,560 to 242,160 PCM bytes. A manually verbalized date/count control kept the same frame count. These counts show model output coverage and do not assess pronunciation or pitch quality. The authenticated HTTPS fixture also rendered a two-block numeric chapter, verified index order and checked the artifact digest.

The Reader normalizer independently produced `дванадцять.` for bare `12` and expanded the mixed date as `Дата: четвертого травня дві тисячі двадцять четвертого року. Було дванадцять яблук?`. Use that transformation for semantic parity before either remote route.

## Reference and checks

The ordered regex tables are derived from MIT `ipa-uk` revision `3faf05ec50fd4880965b6c76f8e479a4f82117f5` (Copyright 2022 lang-uk). The upstream source in turn attributes the Wiktionary pronunciation algorithm. To rebuild the tables and 299 checked fixtures, run `python native/tools/generate_reference.py path/to/pinned-ipa-uk .`.

Run `cmake -S . -B build && cmake --build build && ctest --test-dir build` in an environment providing ICU development files. A separate real-dictionary test is `build/holos_frontend_test fixtures/ipa-reference.tsv /path/to/stress.native.tsv fixtures/stress-full-probe.in fixtures/stress-full-probe.expected`. The 505 stress cases are synthetic examples and dictionary word samples with expected results from the earlier pinned Python stress frontend. Production does not depend on those files.
