# Offline chapters

The [Reader API v1](reader-api-v1.md) defines the HTTPS connection, live PCM and Save Audio contracts for HolosReader #142, including full-book batching and Android cache validation.

## Scope and evidence

The deterministic test uses 24 kHz and original IDs 2/7. CTest checks all sample values, 6,240 zeros after each block, and the exact v2 metadata. The production HTTP integration test takes the binary, assets directory, ORT library and a temporary output directory. It exercises authentication, input rejection, idempotent retry, conflict, queue limits, cancellation, release, concurrent live synthesis and all three downloads. The checked-in Android contract inspected for this checkpoint was OfflineAudioCache.kt at b06d7e598953046362cc85ffc715ef9f68b84537. The Android branch owns settings and Save Audio wiring.

The process-local queue supports ordered multi-chapter jobs, incremental downloads and book-level cancellation. Durable restart recovery and ingestion beyond the job and chapter limits remain open. Chapter workers are independent of tensor batching. Measure time to first PCM and completion at several queue depths with the real backend before selecting a worker count or batch size.

Supertonic 3 has its own reader pipeline (44.1 kHz, language tags, iterative vector estimation and preset styles). Its upstream asset and license revision is 3cadd1ee6394adea1bd021217a0e650ede09a323 in Supertone/supertonic-3 on Hugging Face. Keep its output rate and recipe separate when extending this contract. Set HOLOS_MODEL=supertonic-3, point --assets at the pinned bundle directory, and select HOLOS_SUPERTONIC_VOICE=F1 through F5 or M1 through M5. Each server process advertises the selected preset through /v1/voices. The CPU pipeline runs duration prediction, text encoding, five vector-estimation iterations and vocoding with Ukrainian language tags. Audio reaches the client after vocoding each utterance. The process checks asset hashes before loading and runs a real synthetic utterance before accepting requests. A 44.1 kHz chapter has 11,466 pause samples per block and uses 317.52 MB per hour. English language switching, user-selectable models per request and cross-device audio quality comparisons remain open.

To stage the bundle, download LICENSE, the four ONNX graphs, tts.json, unicode_indexer.json and voice_styles/F1.json through M5.json from the exact upstream revision above. Preserve the onnx/ and voice_styles/ paths. Run the executable with --probe and the selected preset before starting the service. The model uses the upstream BigScience Open RAIL-M license included in the bundle. Native production code never downloads weights. Hardware and stock Triton measurements belong to the separate accelerator test.

## Verification

The production C++ executable passed the v1 HTTPS fixture with the pinned ORT 1.32.0 CPU library for both models. The test used bearer authentication, a private fixture CA, and Linux seccomp to block outbound gateway connections. It checked invalid certificate trust and hostname, live PCM headers, recipe preconditions, idempotent retry, incremental book downloads, SHA-256, original IDs with split blocks, cancellation and queue limits.

The reader's compiled OfflineAudioCache validator accepted all three two-block triplets:

| Source | Hz | Block 2 start/count | Block 7 start/count | PCM bytes |
| --- | ---: | ---: | ---: | ---: |
| Deterministic fixture | 24,000 | 0/24,000 | 30,240/12,000 | 96,960 |
| HolosTTS actual HTTPS download | 24,000 | 0/55,080 | 61,320/35,640 | 206,400 |
| Supertonic 3 actual HTTPS download | 44,100 | 0/133,324 | 144,790/79,658 | 471,828 |

A separate loopback CPU scheduler smoke used eight short live requests in each condition with two live ORT threads and one offline ORT thread. The loaded condition kept a 40-block offline job rendering. HolosTTS median first PCM/completion was 220/770 ms idle and 218/776 ms under load. Supertonic 3 was 673/679 ms idle and 616/625 ms under load. The sample is small and timings varied. Reproduce with `HOLOS_BENCHMARK=1` in `offline_http.py`. These results cover one offline worker and direct CPU inference, not Windows, physical Android clients or GPU performance. See the separate [NVIDIA Triton test scope](triton-cuda-qualification.md).
