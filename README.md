# Holos Reader Server

Run Ukrainian text-to-speech on a computer you control and connect it to [Holos Reader for Android](https://github.com/smyhlin/HolosReader). **Remote TTS** streams narration. **Save Audio** renders chapters that Reader can download and play without the server. The native server runs without a Python service.

## Choose an install

| Install | Target |
| --- | --- |
| [Native release archive](#native-release-archive) | Debian 13 **x86-64**, using the host's shared libraries |
| [Container](docs/docker-and-windows-deployment.md#run-on-linux) | Linux **amd64** with Docker; deploy a published image by digest, or build locally |
| [Build from source](#build-from-source) | Linux x86-64 with a C++20 toolchain |

`base` runs HolosTTS and Supertonic 3 on CPU. `onnx` adds optional Contextual Stress support and the `holos-reader-server-local-emotion` executable. Both include the pinned CPU ONNX Runtime; neither includes models, voice data, credentials, or your library. See [platform limits](docs/docker-and-windows-deployment.md#windows-and-other-platforms) and the separately documented [NVIDIA Triton deployment](docs/triton-native.md).

### Native release archive

Get `SHA256SUMS` and **one** of `HolosReaderServer-v0.2.0-linux-amd64-base.tar.gz` or `HolosReaderServer-v0.2.0-linux-amd64-onnx.tar.gz` from the [release page](https://github.com/smyhlin/HolosReaderServer/releases). Match the checksum file and archive to the same release. On Debian 13:

```sh
sudo apt-get install ca-certificates libcurl4t64 libicu76 libssl3t64 \
  libstdc++6 libopus0 libogg0 zlib1g
```

From the directory containing the downloads:

```sh
(
  set -eu
  variant=base                  # or onnx, matching the archive you downloaded
  package="HolosReaderServer-v0.2.0-linux-amd64-$variant"
  awk -v name="$package.tar.gz" '$2 == name' SHA256SUMS | sha256sum --check
  mkdir -p "$HOME/.local/opt"
  mkdir "$HOME/.local/opt/$package"
  tar -xzf "$package.tar.gz" -C "$HOME/.local/opt/$package"
)
```

The install directory contains `bin/`, `lib/`, `licenses/`, `README.md` and `BUILD-METADATA.txt`. Keep versions in separate directories and keep writable data outside them. The examples below use the base install; change the directory suffix if you chose `onnx`.

### Stage one model

| Model | Default narration | Optional features |
| --- | --- | --- |
| `holos` (HolosTTS FP32) | Speaker 84 (`holos-uk`), 24 kHz PCM, sentence timing | Prepared adaptive voices, FlashSR at 48 kHz, Ogg Opus at supported rates, and private voice enrollment with additional local assets |
| `supertonic-3` | One selected F1–F5 or M1–M5 preset, 44.1 kHz PCM, block timing; first audio follows vocoding of the utterance | No native 44.1 kHz Opus profile; optional multi-model prepared catalog when staged alongside Holos |

The server does not advertise verified word alignment. Check `/v1/capabilities` for the running configuration; Play and Save Audio can offer different recipes and formats. See [model staging and add-ons](docs/operations.md#model-staging) for Supertonic 3 and advanced options.

For HolosTTS, use the provisioning script from the source for your release on a staging machine. Get the source alongside the binary on the [release page](https://github.com/smyhlin/HolosReaderServer/releases), or use the same checkout you build from. Python 3.11 or later with `venv`, pip and NumPy is used only for provisioning. From the source root:

```sh
python3 -m venv .venv
.venv/bin/python -m pip install numpy
mkdir -p "$HOME/.local/share/holos/models"
.venv/bin/python native/tools/provision_models.py "$HOME/.local/share/holos/models/onnx"
```

Allow about 550 MB for HolosTTS. The target must not exist; copy the complete verified bundle and its notice to the serving machine if it was staged elsewhere. For Docker, use the same bundle as a read-only mount. For Supertonic, use [the pinned bundle instructions](docs/operations.md#stage-supertonic-3) instead.

## Start and check the native server

Run as an unprivileged user. With `openssl` installed, prepare a token and a separate writable disk spool. Reuse the existing token on restart rather than regenerating it.

```sh
data="$HOME/.local/share/holos"
install -d -m 0700 "$data/auth" "$data/spool"
(umask 077; set -C; openssl rand -hex 32 > "$data/auth/server-token")
```

```sh
install_dir="$HOME/.local/opt/HolosReaderServer-v0.2.0-linux-amd64-base"
HOLOS_OFFLINE=1 TMPDIR="$data/spool" "$install_dir/bin/holos-reader-server" \
  --assets "$data/models/onnx" \
  --ort-library "$install_dir/lib/libonnxruntime.so" \
  --token-file "$data/auth/server-token"
```

The native listener defaults to `127.0.0.1:8787`. In a second terminal with `curl` and `jq`, check that the gateway is ready and authenticate a synthetic sample:

```sh
data="$HOME/.local/share/holos"
base=http://127.0.0.1:8787
holos() {
  printf 'header = "Authorization: Bearer %s"\n' "$(cat "$data/auth/server-token")" |
    curl --disable --config - -fsS "$@"
}
curl --disable -fsS "$base/healthz"
holos "$base/v1/capabilities"
rate=$(holos "$base/v1/capabilities" | jq -er '.live.sampleRate')
holos --no-buffer -H 'Content-Type: application/json' \
  --data-binary '{"text":"Приві́т! Це переві́рка озву́чення."}' \
  "$base/v1/synthesize" -o sample.pcm
ffplay -f s16le -ar "$rate" -ac 1 sample.pcm
```

`ffplay` is optional. The sample is raw mono PCM16; for a WAV with a chapter index and ready marker, [try a Save Audio job](docs/operations.md#try-save-audio-on-loopback). Container users can run the same checks once the host's loopback port is published.

## Connect Reader and operate the service

![Deployment diagram: Reader connects to a trusted HTTPS proxy in front of the gateway](docs/images/deployment.svg)

Put a [trusted HTTPS reverse proxy](docs/reader-api-v1.md#self-hosted-https) in front of the loopback listener. In Reader's server settings, enter the HTTPS origin and bearer token separately, then test the connection. The certificate must match the DNS name or IP and chain to a CA Reader trusts. This applies on LANs and VPNs too. There is no automatic HTTP fallback. [Direct private-LAN HTTP](docs/ip-and-lan.md#exceptional-no-certificate-http-on-a-directly-connected-private-lan) is a separate opt-in that exposes the token, text and audio to the LAN.

- [Operations](docs/operations.md) — configure authentication, voice profiles, read-only OPDS, metadata sync, search and local dictionaries; back up private state and troubleshoot.
- [Docker and Windows](docs/docker-and-windows-deployment.md) — run, update and roll back containers; see what platforms are qualified.
- [Reader API v1](docs/reader-api-v1.md) — canonical discovery, streaming, Save Audio, and optional endpoint contracts.
- [CPU reference](docs/offline-chapters.md), [ONNX add-on reference](docs/onnx-addon-qualification.md), and [NVIDIA Triton reference](docs/triton-cuda-qualification.md) — configuration-specific test evidence, not blanket device or GPU qualification.

<img src="docs/images/reader-server.webp" alt="Reader connected to the HolosTTS test server, with the private LAN warning visible" width="240">

The screenshot uses a disposable Android emulator and direct HTTP on its isolated virtual LAN. Use trusted HTTPS for a regular deployment.

### Build from source

Install CMake 3.20+, C++20, `pkg-config`, `curl`, and the ICU, libcurl 7.85+, OpenSSL, zlib, Opus and Ogg development packages. Use CPython 3.12 with pip for the runtime extraction; this does not install Python into the serving environment.

```sh
native/tools/fetch_ort.sh .local/ort
cmake -S native -B build/native -DCMAKE_BUILD_TYPE=Release \
  -DHOLOS_ORT_INCLUDE="$PWD/.local/ort/include"
cmake --build build/native -j2
```

Use `build/native/holos-reader-server` with `--ort-library "$PWD/.local/ort/lib/libonnxruntime.so"` and the same staged assets. For source build options and contributor verification, see [operations](docs/operations.md#optional-narration-profiles) and [AGENTS.md](AGENTS.md).

The server is [MIT licensed](LICENSE). See [third-party notices](THIRD_PARTY.md) for upstream code, model and voice terms.
