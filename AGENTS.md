# Working in Holos Reader Server

## Scope and sources of truth

- This repository owns the C++20 speech server, model adapters, packaging, and the server side of [HolosReader #142](https://github.com/smyhlin/HolosReader/issues/142). The Android app and device acceptance live in the HolosReader repository.
- Use [Reader API v1](docs/reader-api-v1.md) for client-visible behavior. Use [operations](docs/operations.md) for setup. Use [offline chapter evidence](docs/offline-chapters.md) for known outputs and benchmark limits.
- Before changing behavior, read the current code and tests. Keep protocol docs, operator examples and tests synchronized with any intentional contract change.
- Keep production serving native. Python is used for asset staging, fixtures and test tooling. Default to the tested direct CPU path for local verification.
- Use English for repository docs and comments. Use synthetic text and disposable credentials in tests and examples.

## Where to work

| Concern | Entry points |
| --- | --- |
| CLI, environment, model selection, startup and signals | `native/src/main.cpp` |
| HTTP framing, authorization, admission, stream and job endpoints | `native/src/gateway.cpp`, `native/include/holos/gateway.hpp` |
| Chapter queue, spool, expiry, cancellation, artifact receipts | `native/src/jobs.hpp` |
| WAV, index, ready publication | `native/src/chapter.hpp` |
| HolosTTS synthesis, frontend and CPU sessions | `native/src/speech.cpp`, `native/src/frontend.cpp`, `native/src/ort_cpu.cpp` |
| Supertonic 3, model pins and provisioning | `native/src/supertonic.cpp`, `native/src/assets.cpp`, `native/tools/` |
| Stock Triton transport and optional native Triton module | `native/src/triton.cpp`, `native/src/triton_custom.cpp`, `native/triton-custom/` |
| Build and verification | `native/CMakeLists.txt`, `native/tests/`, root `Dockerfile` |
| Release candidates and OCI provenance | `.github/workflows/release-docker.yml`, `scripts/verify_server_release_provenance.sh`, `scripts/package_server_release.sh` |

## Invariants to preserve

- Recognize API v1 through `GET /v1/capabilities`. Keep the advertised voice, model recipe, audio format and rate aligned with the actual engine. Live and offline can advertise different recipes. Update recipe identity when changing output-affecting assets or synthesis behavior.
- Stream ordered signed PCM16 little-endian samples. HTTP chunk boundaries are transport framing. Signal a clean end only when synthesis completes. Cancellation and disconnects are observed between inference stages or output windows.
- Keep timing positions in submitted UTF-16 units, not trimmed engine input. Save joins segments with one space. A successful chapter requires speech from every requested segment; storage failures are not model failures.
- Keep profile diagnostics consistent with the active generation. Report probes that ran per runtime, not just the requested warmup flag.
- Offline publication uses canonical mono PCM16 WAV, a TSV index of original block IDs and sample coordinates, and a v2 ready marker published last. Multiple segments of one block share one index row and one 260 ms trailing pause. Keep pauses out of speech counts. Preserve generation identity, exact request-byte retry semantics, and content lengths and SHA-256 receipts.
- Keep synthesis, ingress, queue, storage and download limits explicit. Each process has one live synthesis slot and, when enabled, a separate CPU offline engine. Chapter scheduling and tensor batching are independent.
- Accept text and numeric metadata within the documented bounds. Keep model files and Triton targets operator-controlled. Preserve the loopback default, token requirement for non-loopback binds, and HTTPS boundary for readers. Avoid logging or committing book text, credentials, weights, or rendered audio. Leave Triton inference, management and metrics private.
- Pin authentic HolosTTS and Supertonic 3 files by digest, preserve their licenses, and test the exact requested model assets. Keep direct CPU inference reachable when working on acceleration.

## Build and test

Configure using the pinned headers from `native/tools/fetch_ort.sh`, or point CMake at an existing verified stage:

```sh
cmake -S native -B build/native -DCMAKE_BUILD_TYPE=Release \
  -DHOLOS_ORT_INCLUDE="$PWD/.local/ort/include"
cmake --build build/native -j2
ctest --test-dir build/native --output-on-failure
```

CTest covers the native frontend reference, HTTP socket contract, deterministic chapter layout and Triton wire contract. The last two require Python during CMake configuration. The socket test uses a test engine. Triton wire tests use a peer fixture.

For production entry-point changes, stage real model assets per the [README](README.md) and [operator guide](docs/operations.md). Run this integration test on Linux with `libseccomp.so.2`, OpenSSL and Python. The fixture creates its own certificate and keeps traffic on loopback. The server subprocess has outbound connections blocked.

```sh
HOLOS_MODEL=holos HOLOS_TEST_HTTPS=1 python3 -B native/tests/offline_http.py \
  build/native/holos-reader-server models/onnx .local/ort/lib/libonnxruntime.so \
  "$(mktemp -d)"
```

Repeat with `HOLOS_MODEL=supertonic-3` and the Supertonic bundle for shared gateway/cache changes. For artifact changes, preserve and run the Android `OfflineAudioCache.validate` check with expected IDs 2 and 7 when the validator is available. The deterministic fixture must yield 24,000 and 12,000 speech samples, block 7 start 30,240, and 96,960 PCM data bytes at 24 kHz.

Report exactly which model, backend, platform and test mode ran. Keep socket fixtures, real CPU inference, Triton simulator/mock results, actual GPU execution and real-phone acceptance distinct. Keep tests on loopback unless exercising an explicitly authorized deployment. Keep commits focused on the task and inspect `git diff --check` before handoff.

## Release candidates

- `native/CMakeLists.txt` is the release version source. Verify the exact checkout revision and the matching semver tag's commit, if the tag already exists. Manual runs on `main` must use its current tip. A matching tag must point to a commit reachable from `main`.
- The release workflow defaults to dry-run for manual dispatch. It stages a CI artifact for each Linux/amd64 variant; it does not publish GitHub release assets. Only a qualified semver tag push or explicitly non-dry manual dispatch on `main` can push images to GHCR.
- For local staging, build each Docker variant with `--platform linux/amd64`, `HOLOS_BUILD_ONNX_ADDONS=OFF` for `base` or `ON` for `onnx`, and OCI labels `org.opencontainers.image.version` and `org.opencontainers.image.revision`. Run `scripts/package_server_release.sh <local-image> <version-without-v> <base|onnx> <output-dir>` with Docker, GNU tar and `readelf` (binutils). Generate `SHA256SUMS` in the output directory for both archive filenames when assembling a release.
- Extract from the loaded image, not a running operator deployment. The tar includes application ELF binaries, CPU ONNX Runtime, notices and build metadata; it uses host Debian 13 libraries. Do not bundle model, voice, spool, state, or credential files.
