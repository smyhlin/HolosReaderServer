# Operate Holos Reader Server

Start with the [Linux build and first sample](../README.md). Run one process per selected model and voice. Each process advertises its effective configuration at `GET /v1/capabilities`.

## Configuration reference

CLI options override their corresponding environment variables. Paths are resolved from the process's working directory unless absolute.

| Environment variable | Option | Default and behavior |
| --- | --- | --- |
| `HOLOS_ASSETS` | `--assets` | `models/onnx`. Directory with the selected, staged model bundle. |
| `HOLOS_ORT_LIBRARY` | `--ort-library` | `/opt/onnxruntime/lib/libonnxruntime.so`. For a repo build, point at `.local/ort/lib/libonnxruntime.so`. |
| `HOLOS_MODEL` | | `holos`. Set to `supertonic-3` for that model. |
| `HOLOS_SUPERTONIC_VOICE` | | `F1`. Select F1–F5 or M1–M5 with Supertonic 3. |
| `HOLOS_BIND` | `--bind` | `127.0.0.1`. Native listener accepts a numeric IPv4 address. The HTTPS proxy can front it on IPv4 or IPv6. |
| `HOLOS_PORT` | `--port` | `8787`. Use 0 to allocate a loopback test port. |
| `HOLOS_TOKEN_FILE` | `--token-file` | Unset. Required for the recommended single-owner authenticated deployment. Use a private file with a 32–256 character visible ASCII token, such as the hex token generated in the README. |
| `HOLOS_OWNERS_FILE` | `--owners-file` | Unset. Opt-in multi-owner JSON configuration (version 1) defining per-owner `id`, optional `displayName`, `role` (`owner` or `operator`), bearer `token`/`tokens`, optional `revoked` flag, and optional `maxPrivateVoices`/`maxActiveJobs` quotas. Mutually exclusive with `HOLOS_TOKEN_FILE` and `HOLOS_TOKEN`. Supports live file reload for credential rotation/revocation without restart. |
| `HOLOS_TOKEN` | | Optional environment token source. Configure exactly one token source. |
| | `--migrate-voice-store` | Optional CLI utility path. Atomically migrates legacy flat single-owner voice records into `<dir>/owners/<owner-id>/` (use with `--migrate-owner`, default `deployment-owner-v1`) and exits. |
| `HOLOS_OFFLINE` | | `0`. Set to `1` for Save Audio and provide a token. Uses separate inference sessions or a separate CUDA worker connection. |
| `HOLOS_THREADS` | `--threads` | `4`. Direct CPU live ORT intra-op threads, from 1 to 8. The offline worker uses one CPU thread. |
| `HOLOS_BACKEND` | `--backend` | `cpu`. `triton` is the legacy HolosTTS Play route. Use `triton-cuda` for NVIDIA Holos Play and Save. Supertonic 3 stays on CPU. |
| `HOLOS_TRITON_URL` | `--triton-url` | Unset. Configure the private base URL for a stock Triton worker when selecting that backend. |
| `HOLOS_TRITON_DECODER_BATCH` | `--triton-decoder-batch` | `1`. Set 2–8 with `triton-cuda` to match the [provisioned decoder batch limit](triton-native.md). |
| `HOLOS_STRESS` | `--stress` | Off. Enable the optional HolosTTS dictionary with `1` or the flag after staging the required data. |
| | `--probe` | Synthesize one built-in test and exit without starting the HTTP listener. |
| `TMPDIR` | | Process temporary directory, normally `/tmp` on Linux. The offline worker creates a private `holos-chapters-*` directory under it. |

The server keeps one live request slot. A second synthesis gets 503. The separate offline worker keeps up to four jobs and serves up to two concurrent artifact downloads. The live worker and the offline worker still share the host's CPU, memory and I/O.

## Stage Supertonic 3

The server loads four ONNX graphs and the preset voice from the official upstream bundle. The pinned revision is `3cadd1ee6394adea1bd021217a0e650ede09a323`. These commands stage F1 in a new directory. To use a different preset, change `voice` before downloading and use that same value when launching. Allow roughly 400 MB for this bundle.

```sh
(
  set -eu
  voice=F1
  bundle=models/supertonic-3
  upstream=https://huggingface.co/Supertone/supertonic-3/resolve/3cadd1ee6394adea1bd021217a0e650ede09a323

  mkdir -p models
  mkdir "$bundle"
  mkdir "$bundle/onnx" "$bundle/voice_styles"

  for file in LICENSE onnx/duration_predictor.onnx onnx/text_encoder.onnx \
    onnx/vector_estimator.onnx onnx/vocoder.onnx onnx/tts.json \
    onnx/unicode_indexer.json "voice_styles/$voice.json"; do
    curl -fsSL --retry 2 "$upstream/$file?download=true" -o "$bundle/$file"
  done

  HOLOS_MODEL=supertonic-3 HOLOS_SUPERTONIC_VOICE="$voice" \
    build/native/holos-reader-server --probe --assets "$bundle" \
    --ort-library .local/ort/lib/libonnxruntime.so
)
```

After the probe succeeds, use the same arguments without `--probe` to serve on port 8787. The executable checks file size and SHA-256 before loading graphs. Transfer the full directory with `LICENSE` when staging on a different computer. [Pinned upstream Supertonic 3 bundle](https://huggingface.co/Supertone/supertonic-3/tree/3cadd1ee6394adea1bd021217a0e650ede09a323)

## Try Save Audio on loopback

Start the authenticated server with offline jobs enabled as shown in the [README](../README.md#3-enable-save-audio-and-connect-securely). Run these examples in the same shell from the repository root. They use `curl`, `jq`, and `openssl`, and put the token in a curl configuration supplied over stdin.

```sh
holos() {
  printf 'header = "Authorization: Bearer %s"\n' "$(cat server-token)" |
    curl --config - -fsS "$@"
}

base=http://127.0.0.1:8787
recipe=$(holos "$base/v1/capabilities" | jq -er '.offline.recipe')
job=$(openssl rand -hex 16)
body=$(jq -nc --arg recipe "$recipe" '{
  config: {recipe: $recipe, speed: 1},
  chapters: [{id: 3, blocks: [
    {id: 2, text: "Привіт!"},
    {id: 7, text: "Це другий абзац."}
  ]}]
}')
holos -X PUT -H 'Content-Type: application/json' --data-binary "$body" \
  "$base/v1/jobs/$job"
```

Check progress until chapter 3 reports `ready: true`. A successful chapter can be downloaded while later chapters are still rendering.

```sh
holos "$base/v1/jobs/$job" | jq
```

Download the three files into a private directory. This example verifies each SHA-256 receipt before playing the WAV. Use a single shell so `base`, `job`, and the helper are available.

```sh
(
  set -eu
  out=$(mktemp -d)
  for name in chapter.wav chapter.wav.idx chapter.wav.ready; do
    holos -D "$out/headers" -o "$out/$name" \
      "$base/v1/jobs/$job/chapters/3/$name"
    hash=$(awk 'tolower($1) == "x-holos-content-sha256:" {print $2}' "$out/headers" | tr -d '\r')
    printf '%s  %s\n' "$hash" "$out/$name" | sha256sum --check
  done
  rm "$out/headers"
  printf 'Chapter files are in %s\n' "$out"
  holos -X DELETE "$base/v1/jobs/$job"
  ffplay "$out/chapter.wav"
)
```

For the reader's atomic cache procedure and file layouts, use the [v1 contract](reader-api-v1.md#save-audio). A client also checks expected IDs, frame bounds, sample rate, generation, declared lengths and recipe before publishing.

## HTTPS, storage, and retention

- Run the gateway as an unprivileged user. Bind it to loopback and configure a trusted HTTPS reverse proxy for access from another device. Keep the certificate identity, the reader URL, and the proxy configuration consistent. See [IP-only HTTPS and opt-in LAN discovery](ip-and-lan.md) and the [NGINX example](reader-api-v1.md#self-hosted-https).
- Keep model storage read-only during serving. Put the token in an owner-readable file. Limit inbound access to the intended users or network and keep the Triton ports private. The operator token grants access to all jobs in the process.
- Plan around 172.8 MB of output/hour for HolosTTS and 317.52 MB/hour for Supertonic 3. Configured job limits allow up to 256 MiB of PCM per chapter and 1 GiB per book generation. Four large jobs can approach 4 GiB plus sidecars, file metadata and download staging on the client. Set `TMPDIR` to a writable volume sized for the workload. Avoid memory-backed storage for large jobs.
- Download ready chapters promptly. Terminal jobs expire after 15 minutes. Server restart discards the catalog. On graceful exit the server cleans its spool. After a crash, check that the owning process has stopped before removing an abandoned `holos-chapters-*` directory.

## Container packaging

The Dockerfile builds the native binary and includes its runtime libraries and notices. It expects externally staged model assets. Example for a loopback-published HolosTTS live server:

```sh
docker build --platform linux/amd64 -t holos-reader-server:dev .
docker run --rm --read-only --tmpfs /tmp -p 127.0.0.1:8787:8787 \
  --user "$(id -u):$(id -g)" \
  --mount "type=bind,src=$(pwd)/models/onnx,dst=/models,readonly" \
  --mount "type=bind,src=$(pwd)/server-token,dst=/run/holos-token,readonly" \
  -e HOLOS_TOKEN_FILE=/run/holos-token holos-reader-server:dev
```

The image listens on all interfaces inside the container. The example limits host publishing to loopback. To enable Save Audio, add `HOLOS_OFFLINE=1` and a private writable storage mount, and set `TMPDIR` to that mount. Configure trusted HTTPS on the host for reader access. On Windows the intended path uses the Linux image under WSL 2 or a compatible container host. Container and Windows runtime verification is pending.

## Troubleshooting

| Symptom | Check |
| --- | --- |
| Startup fails with a model checksum error | Compare the asset location, selected model, voice, and pinned revision. Stage a fresh bundle and run `--probe`. |
| ORT fails to load | Check the shared library path and architecture. Use the runtime staged by `fetch_ort.sh`. |
| Health works but capabilities return 401 | Health is unauthenticated. Confirm the token file and header used on `/v1/*`. |
| Offline capabilities are null | Enable `HOLOS_OFFLINE=1`, configure a token, and restart. |
| A render returns 412 | Rediscover capabilities. The configured render recipe has changed since the client last checked it. |
| Requests return 503 | Honor `Retry-After` when present. Release finished jobs and check concurrent downloads and live requests. |
| The reader reports a TLS error | Verify the certificate chain, SAN for the selected host or IP, expiry, and proxy chain. |
| Live audio stalls or ends early behind the proxy | Turn response buffering off, preserve stream errors, and propagate client disconnects. Check the proxy’s timeouts. |
| A finished chapter is absent after restart | Resubmit outstanding chapters using their source IDs. Published local cache entries can be used offline. |

## Optional Emotion Pacing

The [operator-local profile](emotion-operator-local-profile.md) can expose the same prepared-block classifier for live and saved narration when the operator provisions the pinned model and tokenizer with reviewed terms. The configuration is off by default. A failed optional profile leaves ordinary synthesis available and excludes Emotion from capabilities.

### Serve Holos and Supertonic from the same endpoint

Stage all ten pinned Supertonic styles, `F1`–`F5` and `M1`–`M5`, in the Supertonic bundle. With Holos adaptive narration and offline jobs enabled, set `HOLOS_SUPERTONIC_ASSETS` to that separate directory. For containers, mount it read-only and use its in-container path for the variable. Each operation shares its Supertonic model sessions across the ten styles.

Holos uses 24 kHz PCM and supports a 48 kHz FlashSR profile. Supertonic uses its original 44.1 kHz PCM. The app negotiates one compatible family for a narration plan and all segments of a saved job. Existing clients can continue to use the Holos catalog and its original job recipe. Clients that understand `preparedVoiceCatalog` can also select Supertonic for Play and Save Audio.

### Mixed adaptive roles and Dynamic Emotions

Reader requests the optional mixed PCM catalogs with `X-Holos-Voice-Catalog: mixed-pcm-v1`. A mixed plan negotiates one 48 kHz PCM stream and compatible chapter WAV. The normal catalog keeps each voice's native rate. With FlashSR on, Holos roles use FlashSR and Supertonic roles use streaming rate conversion. The selected job catalog, voice IDs and exact recipes still bind every segment and the idempotency receipt.

To offer Dynamic Emotions, build with `HOLOS_BUILD_ONNX_ADDONS=ON`, start `holos-reader-server-local-emotion` with authenticated loopback and offline jobs, and set `HOLOS_EMOTION_ASSETS` to a read-only directory containing the pinned `model_quantized.onnx` and `tokenizer.json`. These are from the [publisher's INT8 export](https://huggingface.co/speed-brain-ai/speedbrain-emotion-uk-onnx/tree/697874900d7bab7b17904a9b75250c8a23b400c1) of the Ukrainian EmoBench classifier. Provision the weights independently of the source repository and containers. The server checks both hashes and runs distinct joy and neutral controls before advertising the option.

See the [HomePC ONNX qualification](onnx-addon-qualification.md) for exact mounted pins, previously verified combinations and the remaining upstream terms.

The classifier reads the beginning of each prepared paragraph within its 128-token limit. The synthesizer receives all prepared text. The model adjusts speech speed and paragraph pauses. Anger, disgust and surprise may be misclassified. The same policy is used by live playback and offline jobs, including FlashSR and contextual stress. Dynamic Emotions is off until explicitly enabled in Reader. A failed classifier startup leaves the ordinary endpoint available. An authenticated explicit paragraph pacing or Save request then returns `422 emotion_unavailable`. A failed requested classification returns an error instead of changing the audio profile silently.

## Private voice enrollment

See the [private Holos voice enrollment guide](private-voice-enrollment.md) for the pinned encoder, private state directory, HTTPS configuration, and compatibility contract.

## Optional local dictionary and translation

Set `HOLOS_DICTIONARY_DIR` or pass `--dictionary-dir <path>` (a directory of `.hdict` packs or a single `.hdict` file) alongside bearer token or multi-owner authentication to advertise optional server dictionary and translation support in `GET /v1/capabilities`. The feature is off by default, uses only operator-configured local packs (`externalTransfer: false`), and never logs or retains queried words or approved context snippets.
