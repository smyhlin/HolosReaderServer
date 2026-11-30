# Holos Reader Server

Run Ukrainian text-to-speech on a computer you control. The server can stream narration as raw PCM for **Remote TTS** and render **Save Audio** chapters that a compatible reader can play offline. The native server runs on Linux x86-64 using C++20 and ONNX Runtime. The runtime needs no Python service.

The server API and offline cache have been tested with both CPU models. The Android settings, Remote TTS playback and Save Audio integration are tracked in [HolosReader #142](https://github.com/smyhlin/HolosReader/issues/142). Use the commands below to try the server independently of the app.

| Model | What the server offers | Live rate |
| --- | --- | --- |
| **HolosTTS** (default) | Ukrainian FP32 streaming with the pinned Speaker_84 preset, advertised as `holos-uk` | 24,000 Hz |
| **Supertonic 3** | Ukrainian CPU synthesis with one operator-selected F1–F5 or M1–M5 preset. Audio starts after the model vocodes the utterance. | 44,100 Hz |

## 1. Build on Linux x86-64

Install a C++20 toolchain, CMake 3.20+, pkg-config, the ICU4C, libcurl 7.85+ and OpenSSL development libraries, and Python 3.12 with venv and pip. The model and runtime downloads happen during setup. Have roughly 550 MB available for the HolosTTS model in addition to build files and the ONNX Runtime library.

From the repository root:

```sh
native/tools/fetch_ort.sh .local/ort

cmake -S native -B build/native -DCMAKE_BUILD_TYPE=Release \
  -DHOLOS_ORT_INCLUDE="$PWD/.local/ort/include"
cmake --build build/native -j2
ctest --test-dir build/native --output-on-failure

python3.12 -m venv .venv
.venv/bin/python -m pip install numpy
mkdir -p models
.venv/bin/python native/tools/provision_models.py models/onnx
```

Provision into a new model directory. You can copy a complete staged bundle, including its notice, to the server and point the executable at it. For Supertonic setup, see the [model staging instructions](docs/operations.md#stage-supertonic-3).

## 2. Start the server and listen to a sample

Start in one terminal. The gateway binds to loopback by default and runs a synthetic inference before it starts listening.

```sh
build/native/holos-reader-server \
  --assets models/onnx \
  --ort-library .local/ort/lib/libonnxruntime.so
```

In another terminal:

```sh
curl -fsS http://127.0.0.1:8787/healthz
curl -fsS http://127.0.0.1:8787/v1/capabilities

curl -fsS --no-buffer -H 'Content-Type: application/json' \
  --data '{"text":"Приві́т! Це переві́рка озву́чення."}' \
  http://127.0.0.1:8787/v1/synthesize -o sample.pcm
ffplay -f s16le -ar 24000 -ac 1 sample.pcm
```

The sample is raw PCM. Save Audio returns WAV and two companion files. Read the live sample rate from capabilities when switching models.

## 3. Enable Save Audio and connect securely

Generate a bearer token in a private file. To enable Save Audio, stop the local demo and start the server with that file and `HOLOS_OFFLINE=1`:

```sh
(
  umask 077
  set -C
  openssl rand -hex 32 > server-token
)

HOLOS_OFFLINE=1 build/native/holos-reader-server \
  --token-file server-token \
  --assets models/onnx \
  --ort-library .local/ort/lib/libonnxruntime.so
```

The [operator guide](docs/operations.md#try-save-audio-on-loopback) walks through submitting a job, checking readiness, and downloading and verifying the chapter. Each chapter becomes available as soon as it is ready. The server holds temporary audio and expires finished jobs. Download the files before deleting a job or shutting down the server.

For a reader on another device, keep the gateway on loopback and serve it through a **trusted HTTPS reverse proxy**. Use a hostname or IP covered by the server certificate and a chain the client trusts. This applies on a LAN, VPN or remote network. Keep the token out of the URL. The [HTTPS configuration](docs/reader-api-v1.md#self-hosted-https) includes an NGINX example, scope for the proxy, and logging guidance.

## Documentation

| I want to… | Start here |
| --- | --- |
| Configure the service, stage Supertonic, try a job, run a container or troubleshoot | [Operations](docs/operations.md) |
| Build a client or work on the Android integration | [Reader API v1](docs/reader-api-v1.md) and [HolosReader #142](https://github.com/smyhlin/HolosReader/issues/142) |
| Verify WAV/index compatibility and CPU measurements | [Offline chapters](docs/offline-chapters.md) |
| Work on the Ukrainian frontend or optional stress dictionary | [Native frontend](docs/frontend-native.md) |
| Accelerate Holos Play and Save on NVIDIA | [Stock Triton and CUDA batching](docs/triton-native.md), [experimental custom backend](docs/triton-custom.md) and [measurement plan](docs/serving-and-export.md) |
| Contribute code or documentation | [AGENTS.md](AGENTS.md) |

## Verification status

The production gateway has passed loopback HTTP and trusted HTTPS integration fixtures with the pinned CPU models. The reader’s cache validator has accepted their downloaded chapters. The [NVIDIA CUDA qualification](docs/triton-cuda-qualification.md) records the GPU, worker image and exact Play / Save test scope. Windows hosting and device acceptance are tracked independently. The Triton wire and custom-backend tests use controlled peers or an ABI mock.

The source is [MIT licensed](LICENSE). See [third-party components](THIRD_PARTY.md) for model, voice and dependency terms.
