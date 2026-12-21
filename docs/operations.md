# Operate Holos Reader Server

Install the [native archive](../README.md#native-release-archive) or [container](docker-and-windows-deployment.md#run-on-linux) first. Use [Reader API v1](reader-api-v1.md) for wire behavior and authenticate `GET /v1/capabilities` to check what this process actually serves.

## Configuration reference

CLI options override corresponding environment variables. Use absolute paths in a service and paths **inside the container** for its configuration. Boolean options use `1` to enable unless noted.

| Environment | CLI | Behavior |
| --- | --- | --- |
| `HOLOS_ASSETS` | `--assets` | Model bundle. Native default `models/onnx`; container default `/models`. |
| `HOLOS_ORT_LIBRARY` | `--ort-library` | Defaults to `/opt/onnxruntime/lib/libonnxruntime.so`. Pass `<install>/lib/libonnxruntime.so` for an archive or `.local/ort/lib/libonnxruntime.so` for a source build. |
| `HOLOS_MODEL` | — | `holos` by default (FP32), `supertonic-3`, or `holos-int8` with separately pinned INT8 assets on CPU. The FP32 staging script does not produce the INT8 bundle. |
| `HOLOS_SUPERTONIC_VOICE` | — | `F1` by default; standalone Supertonic accepts `F1`–`F5` or `M1`–`M5`. |
| `HOLOS_BIND`, `HOLOS_PORT` | `--bind`, `--port` | Native `127.0.0.1:8787`; container `0.0.0.0:8787` internally. The listener takes a numeric address, including `::1` for IPv6 loopback. Use port `0` for an ephemeral local test port. A non-loopback bind requires auth. |
| `HOLOS_TOKEN_FILE`, `HOLOS_OWNERS_FILE`, `HOLOS_TOKEN` | `--token-file`, `--owners-file`, — | Mutually exclusive. Prefer a private credential file; no auth is intended only for loopback development. |
| `HOLOS_OFFLINE`, `TMPDIR` | — | Save Audio defaults off and requires auth. Use a private writable disk directory for chapter spooling; otherwise the Linux temporary directory is used. |
| `HOLOS_THREADS` | `--threads` | `4` live ORT intra-op threads on CPU (1–8); the offline CPU engine uses separate sessions with one thread. |
| `HOLOS_BACKEND`, `HOLOS_TRITON_URL`, `HOLOS_TRITON_DECODER_BATCH` | `--backend`, `--triton-url`, `--triton-decoder-batch` | Supported release lane uses `cpu` with bundled ORT. See [HolosTTS with Triton](triton-native.md) for `triton` / `triton-cuda` and `triton-cuda` decoder batching (1–8). Keep inference, management and metrics private. |
| `HOLOS_OPDS_LIBRARY_DIR` | `--opds-library-dir` | Opt-in read-only EPUB catalog. |
| `HOLOS_SYNC_STATE_DIR`, `HOLOS_SEARCH_STORE` | `--sync-state-dir`, `--search-store` | Separate private writable directories; both require auth and are off by default. |
| `HOLOS_ANNOTATION_INDEXING` | `--disable-annotation-indexing` | `0` or the flag opts out of indexing annotation text for search. It does not turn off storage, sync, or export. |
| `HOLOS_DICTIONARY_DIR` | `--dictionary-dir` | One local `.hdict` file or a directory of packs; requires auth. |
| `HOLOS_TIMING_DIAGNOSTICS` | `--timing-diagnostics` | Off by default; enables sanitized timing/capacity and model diagnostics. |
| `HOLOS_OPENAI_SPEECH_ADAPTER` | `--openai-speech-adapter` | Off by default; enables the [limited speech endpoint](openai-speech-adapter-evaluation.md) for private clients. It uses the live slot and raw-input path, not Reader's preprocessing. |
| `HOLOS_WARMUP`, `HOLOS_MEMORY_BUDGET_MB` | `--no-warmup`, `--memory-budget-mb` | Warmup is normally on; `0` skips it. A positive budget is in MiB and checks startup RSS; it is not an OS memory limit. |
| — | `--probe` | Runs a synthetic inference check and exits without listening; not an end-to-end check of Save Audio or the ingress. |

## Authentication and transport

**One owner:** A token file should be owned by the service user, mode `0600`, and contain one random 32–256 character visible ASCII token. Use the [README token command](../README.md#start-and-check-the-native-server) to generate a hex token. All devices with that token share the `deployment-owner-v1` scope, including its jobs, annotations and private voices. Rotating a single token file requires a restart; the owner ID does not change.

**Multiple owners:** Set `--owners-file` instead of the single token and give each owner a different random credential. The file is JSON with `version: 1` and an `owners` array. Run this without shell tracing to create a private file with a standard owner and diagnostics operator. Distribute each token privately and do not share the registry.

```sh
(
  set -euC
  umask 077
  auth="$HOME/.local/share/holos/auth"
  install -d -m 0700 "$auth"
  owner_token=$(openssl rand -hex 32)
  operator_token=$(openssl rand -hex 32)
  printf '{"version":1,"owners":[{"id":"reader-a","role":"owner","token":"%s"},{"id":"ops","role":"operator","token":"%s"}]}\n' \
    "$owner_token" "$operator_token" > "$auth/owners.json"
)
```

Keep each `id` stable; `displayName` is optional and does not set the storage partition. `maxPrivateVoices` (default 8 per owner, inclusive range 1–64) and `maxActiveJobs` optionally lower or raise per-owner limits within the supported bounds; `revoked: true` disables an identity's credentials. `operator` can inspect diagnostics, not another owner's state or jobs. OPDS and dictionary packs are shared operator-provided inputs, not private per-owner libraries. To rotate, add the new credential to that owner's `tokens` array alongside the old one, verify it, then remove the old credential. Replace valid JSON atomically at the same path; requests reload changed files and reject invalid updates by keeping the last valid configuration. Verify revoked credentials return `401`. For that to work in Docker, mount the **directory**, not the file inode. Before switching a pre-existing single-owner deployment, back up the stores and preserve the original owner's ID if it should retain access. See [private voice migration](private-voice-enrollment.md) before converting older flat voice records.

**Reader access:** Keep the gateway unprivileged and the normal host listener on loopback. Use the [trusted HTTPS proxy example](reader-api-v1.md#self-hosted-https). Test the exact DNS or IP origin using its trusted chain, with no `curl -k`, then test it from Reader. Restrict access with ingress/firewall policy, disable logging of tokens, paths carrying private identifiers and request bodies, and disable upstream response buffering and automatic retry. Keep `/healthz` on the local monitoring path.

[Direct private-LAN HTTP](ip-and-lan.md#exceptional-no-certificate-http-on-a-directly-connected-private-lan) requires `--allow-private-lan-http`, auth, an explicit nonzero port and an exact address on an eligible directly attached interface. It is not exposed by the loopback Docker example and is not a fallback for broken HTTPS. Use only the explicit client flow on a trusted local segment with a dedicated test token: the token and content are sent unencrypted. Private enrollment and loopback-only profiles do not run in this mode.

## Model staging

Use the [HolosTTS provisioning command](../README.md#stage-one-model) for the primary FP32 voice. Stage a new bundle instead of replacing files in a directory used by the running server. Review and keep model and voice notices.

For CPU `HOLOS_MODEL=holos-int8`, use `holos_onnx.json` and the four graph files from the pinned [upstream `onnx-int8/` directory](https://huggingface.co/patriotyk/HolosTTS/tree/5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f/onnx-int8). Add `speaker-84.f32le` (and any selected alternate embeddings) and `HolosTTS-LICENSE` from the verified FP32 staging output. Keep the two bundles separate and run `--probe` against the new directory. The [server's asset pins](../native/src/assets.cpp) reject mismatched model files.

### Stage Supertonic 3

To stage the pinned standalone F1 voice, run the following with `curl` on the staging host. Change `voice` to select a different preset, or set `styles` to all ten space-separated presets for the combined catalog below. Allow roughly 400 MB.

```sh
(
  set -eu
  voice=F1
  styles="$voice"
  models="$HOME/.local/share/holos/models"
  bundle="$models/supertonic-3"
  upstream=https://huggingface.co/Supertone/supertonic-3/resolve/3cadd1ee6394adea1bd021217a0e650ede09a323
  mkdir -p "$models"
  mkdir "$bundle"
  mkdir "$bundle/onnx" "$bundle/voice_styles"
  for file in LICENSE onnx/duration_predictor.onnx onnx/text_encoder.onnx \
    onnx/vector_estimator.onnx onnx/vocoder.onnx onnx/tts.json onnx/unicode_indexer.json; do
    curl -fsSL --retry 2 "$upstream/$file?download=true" -o "$bundle/$file"
  done
  for style in $styles; do
    file="voice_styles/$style.json"
    curl -fsSL --retry 2 "$upstream/$file?download=true" -o "$bundle/$file"
  done
)
```

Launch with `HOLOS_MODEL=supertonic-3 HOLOS_SUPERTONIC_VOICE=F1` and change `--assets` (or the `/models` mount source) to `supertonic-3`. Use `--probe` with the native [install's binary and ORT library](../README.md#start-and-check-the-native-server) before serving, or verify container startup; the runtime checks the selected files against its pins. Standalone Supertonic serves 44.1 kHz PCM with block timing. It does not offer Holos-only profiles or native-rate Opus.

### Optional narration profiles

- **Adaptive Holos TTS:** Stage with `.venv/bin/python native/tools/provision_models.py --adaptive-voices <new-dir>`, then enable `--adaptive-voices` (`HOLOS_ADAPTIVE_VOICES=1`). For the full [pinned Holos catalog](adaptive-voice-parity.md), stage with `--all-voices` and enable `--all-holos-voices` (`HOLOS_ALL_VOICES=1`, implies adaptive).
- **Holos + Supertonic:** With `HOLOS_MODEL=holos`, adaptive voices and Save Audio enabled, set `HOLOS_SUPERTONIC_ASSETS` to a separate Supertonic bundle containing all ten styles. The ordinary prepared catalog keeps Holos at 24 kHz and Supertonic at 44.1 kHz. Compatible clients can request the mixed catalog with `X-Holos-Voice-Catalog: mixed-pcm-v1` for a unified 48 kHz PCM timeline. Negotiate each operation and plan from capabilities; do not substitute voices or recipes.
- **FlashSR and Opus:** Stage the pinned [FlashSR graph](flashsr-profile.md#operator-setup) in the Holos bundle and enable `--flashsr` (`HOLOS_FLASHSR=1`) for an optional 48 kHz profile. Where offered, the mixed FlashSR catalog uses FlashSR on Holos and rate conversion on Supertonic. The build must include Opus/Ogg support and the selected 24 or 48 kHz profile must advertise Opus before requesting it. The default formats stay PCM for live and WAV for Save.
- **Stress:** The [legacy static stress table](frontend-native.md) uses `--stress` (`HOLOS_STRESS=1`) on Holos and is incompatible with adaptive and FlashSR profiles. [Contextual Stress](contextual-stress-profile.md) instead requires an `onnx` build (or CMake `-DHOLOS_ENABLE_CONTEXTUAL_STRESS=ON`), prepared Holos, offline jobs, loopback, file-based auth and `--contextual-stress-manifest` pointing to reviewed operator-local assets. Do not enable static stress with it.
- **Dynamic Emotions:** Use the `onnx` build's `holos-reader-server-local-emotion` with prepared Holos, offline jobs, loopback and file-based auth. Set `HOLOS_EMOTION_ASSETS` to the read-only directory holding the pinned INT8 graph and tokenizer after reviewing the [exact pins and terms](onnx-addon-qualification.md#dynamic-emotions-int8). The source switch is CMake `-DHOLOS_BUILD_OPERATOR_LOCAL_EMOTION=ON` (build output `holos_reader_server_local_emotion`); `HOLOS_BUILD_ONNX_ADDONS=ON` is the **Docker build argument**, not a CMake option. The [bounded F16 laboratory profile](emotion-operator-local-profile.md) is separate. Optional model startup failure can leave narration available without the requested add-on; verify authenticated capabilities, not just `/healthz`.
- **Private voice enrollment:** Follow the [encoder and store guide](private-voice-enrollment.md). Configure both `HOLOS_VOICE_ENCODER_ASSETS` and `HOLOS_PRIVATE_VOICE_STORE` with prepared adaptive Holos, offline jobs, loopback and file-based auth. The sample WAV is not retained; the embedding and enrollment metadata are private durable state.

## OPDS, sync, search, and dictionary

| Feature | Set up and verify |
| --- | --- |
| [OPDS 1.2](reader-api-v1.md#opt-in-read-only-opds-12-catalog---opds-library-dir) | Put only intended EPUB editions in a dedicated read-only library and set `HOLOS_OPDS_LIBRARY_DIR`. Use `https://<reader-host>/v1/opds/catalog.xml` in a compatible client. With auth enabled, use Bearer or Basic with the token as the password on OPDS only. Clients can browse and download, not upload or change files. Publish replacements as complete files; if an edition changes during browsing, refresh the catalog. |
| [Metadata sync](reader-api-v1.md#opt-in-cross-device-metadata-sync---sync-state-dir) | Set `HOLOS_SYNC_STATE_DIR` to a private persistent directory, enable auth and opt in on each Reader device with credentials for the **same owner ID**. Check `/v1/sync/status`. Sync transfers positions, bookmarks and annotations, not EPUBs, audio or reading statistics; import the same edition on each device. |
| [Search and annotations](reader-api-v1.md#opt-in-library-search--annotation-export---search-store) | Set `HOLOS_SEARCH_STORE` to another private persistent directory with auth. Keep it backed up; it can contain notes, quotes, book text/index data and direct annotations. Sync and search are independent features; enabling both projects synced annotations into the same owner's search and export. |
| [Local dictionary and translation](reader-api-v1.md#opt-in-server-dictionary-and-translation---dictionary-dir) | Mount the operator-provided packs read-only and set `HOLOS_DICTIONARY_DIR` with auth. Inspect `dictionary.languagePairs` and modes in capabilities before enabling Reader queries; translations are limited to installed directions and entries. There is no external provider and the server does not retain query or approved context text. This is separate from the pronunciation stress table. |

A `.hdict` pack is UTF-8 text with `# key: value` headers (`id`, `name`, `source_lang`, `target_lang`, and optionally `license`, `attribution`, `version`). Use actual tabs between `headword`, `stressed form`, `part of speech`, `definition`, optional `translation`, and optional `example`. For a disposable pack, `printf` can produce a valid test file; use an empty directory or a new filename:

```sh
printf '# id: sample-uk-en\n# source_lang: uk\n# target_lang: en\nліхтар\tліхта́р\tіменник\tОсвітлювальний прилад.\tlantern\n' > sample-uk-en.hdict
```

## Try Save Audio on loopback

Start the authenticated server with `HOLOS_OFFLINE=1`. Use the `holos` helper and `base` variable from the [README smoke sample](../README.md#start-and-check-the-native-server), with the token for the intended owner. These commands require `jq`, `openssl` and `sha256sum`.

```sh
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
holos "$base/v1/jobs/$job" | jq
```

Keep the key and exact body bytes for a retry. Repeat the status request until chapter `3` reports `ready: true`; inspect `failureCode` if the job fails. Download the triplet and check exact hashes **before** releasing the job:

```sh
(
  set -eu
  out=$(mktemp -d)
  for name in chapter.wav chapter.wav.idx chapter.wav.ready; do
    holos -D "$out/headers" -o "$out/$name" "$base/v1/jobs/$job/chapters/3/$name"
    hash=$(awk 'tolower($1) == "x-holos-content-sha256:" {print $2}' "$out/headers" | tr -d '\r')
    printf '%s  %s\n' "$hash" "$out/$name" | sha256sum --check
  done
  rm "$out/headers"
  printf 'Chapter files: %s\n' "$out"
  holos -X DELETE "$base/v1/jobs/$job"
)
```

Reader also verifies lengths, recipe, request identity and source block coverage before publishing. See [Save Audio v1](reader-api-v1.md#save-audio) for limits, artifact retention, and interrupted downloads.

## Storage, backups, and upgrades

Keep three separate storage areas; mount optional libraries and packs read-only, like models.

| Data | Placement and lifecycle |
| --- | --- |
| Models, preset voices, add-on weights and notices | Read-only while serving. Keep a verified copy or reproducible pins. Keep EPUB and dictionary sources outside the install and back them up separately as needed. |
| Save Audio spool (`TMPDIR`) | Private writable local disk; not a backup or a server-side library. One process serves up to two artifact downloads and has one live synthesis slot. It retains four jobs in single-owner mode; multi-owner capacity is set at startup to four times the number of configured owners, capped at 64, with separate per-owner quotas. Allow up to 256 MiB PCM per chapter and 1 GiB PCM per job, plus room for artifacts and sidecars. Unconsumed terminal jobs normally expire after 15 minutes; admitted downloads have bounded retry grace. Download useful chapters first. Restart loses all job IDs, even on a persistent mount. Graceful shutdown cleans the spool; remove abandoned `holos-chapters-*` directories only after confirming no process uses them. |
| Credentials and optional durable state | Keep credentials `0600`, and use distinct service-owned `0700` directories for sync, search and private voices on local storage with POSIX permissions and atomic rename. Back up the entire stores, including rotated sync segments, generation files and tombstones. Do not put private voice data or credentials in shared backups. |

### Run as a systemd user service

After the [native install](../README.md#native-release-archive) and loopback check, stop the foreground copy. As the same unprivileged user, save this as `~/.config/systemd/user/holos-reader-server.service` (create that directory if needed). `%h` resolves to the user's home directory. Adjust the archive directory or model options to match your installation.

```ini
[Unit]
Description=Holos Reader Server

[Service]
Environment=HOLOS_OFFLINE=1
Environment=TMPDIR=%h/.local/share/holos/spool
ExecStart=%h/.local/opt/HolosReaderServer-v0.2.0-linux-amd64-base/bin/holos-reader-server --assets %h/.local/share/holos/models/onnx --ort-library %h/.local/opt/HolosReaderServer-v0.2.0-linux-amd64-base/lib/libonnxruntime.so --token-file %h/.local/share/holos/auth/server-token
Restart=on-failure
RestartSec=5
TimeoutStopSec=120
UMask=0077

[Install]
WantedBy=default.target
```

Run `systemctl --user daemon-reload` and `systemctl --user enable --now holos-reader-server`. Inspect `journalctl --user -u holos-reader-server` for failures. For unattended boot without a login, arrange for the administrator to enable lingering for the service user. A normal restart uses `SIGTERM` and reopens durable state, not job history.

### Update or restore

1. Record the current release checksum or container digest, model bundle, runtime options and enabled capabilities. Download ready chapters and stop job submissions before the maintenance window.
2. Stop gracefully. Take a restricted, encrypted backup of the persistent directories and service configuration as one snapshot, preserving ownership and modes. Store secrets separately or encrypt them with tighter access. Do not back up scratch spools. Keep a restore copy of the old installation and its pinned model bundles.
3. Install the new archive alongside the old one (or [pull the new digest](docker-and-windows-deployment.md#upgrade-or-roll-back)). For a preflight, use disposable copies of state and a separate loopback port. Never run two instances against the same writable directories. Move the supervisor to the new version, start it, then check local health, authenticated capabilities and a synthetic Play/Save job through the intended ingress. Verify enabled optional features and operator identity before reopening to clients.
4. To roll back, stop the new process and restart the old binary/runtime and config. If store compatibility is unknown, restore the full matching pre-upgrade snapshot, not individual journal files. Keep the newer state separately for recovery. Restoring old state drops changes made after the snapshot; check sync status and reconcile clients before ordinary sync resumes. Resubmit unfinished Save Audio jobs with new keys; previously validated Reader downloads are independent.

## Troubleshooting

Start with local `/healthz`, then authenticated `/v1/capabilities`, then the same capabilities through trusted HTTPS. Use synthetic text. The default proxy example serves only `/v1/`, so a public `/healthz` returning `404` is expected. With `HOLOS_TIMING_DIAGNOSTICS=1` and appropriate auth, `/v1/diagnostics/timings` reports slots, queue and spool pressure; `/v1/diagnostics/models` reports the active model, warmup, recipes and memory. Restrict diagnostics to operators; don't expose them through a public proxy if not needed.

Read `/v1/diagnostics/models` before the first Play and Save. `initMs` covers model setup through offline and optional runtime registration, excluding synthetic synthesis probes. `warmupMs` sums those probes, including alternate speakers and the full FlashSR renders. `warmed` means every configured synthesis path completed at least one startup probe, not that every preset ran or that first-request latency is guaranteed. These values stay fixed for the generation.

`warmup` separates primary `live` and `offline`, additional Supertonic `mixedLive` and `mixedOffline`, and `flashLive` and `flashOffline`. Each reports registered `presets`, completed `probes`, `warmed` and `warmupMs`; `null` means no such path was reported. Presets share a runtime within each group. FlashSR also uses the corresponding Holos model, but its probes don't count as plain Play or Save probes. Plain non-adaptive CPU Save, standalone Supertonic Save and mixed Supertonic groups start without their own probes. With `--no-warmup`, all serving paths report zero probes. Compare the first and subsequent requests for the same synthetic text, voice and add-ons separately for Play and Save.

| Symptom | Check |
| --- | --- |
| Startup exits before listening | Inspect stderr or service/container logs. Test `--probe` on the exact model bundle. For ORT failures check the explicit `.so` path, x86-64 and missing host libraries with `ldd` on the trusted binary and ORT library. An unsupported model, preset or asset digest needs the matching staged bundle. |
| `401` on `/v1/*`, or `403` on diagnostics | Verify the token file/owner rotation and proxy passthrough. `/healthz` does not check auth. Multi-owner diagnostics require `operator`. |
| Offline is `null`; an add-on is missing | Check `HOLOS_OFFLINE`, authentication, the selected executable, model, mount paths and loopback requirements; review startup logs for the exact profile. |
| TLS failure or short/stalled live audio | Check SAN, expiry and trust on the Android device. Check proxy HTTP/1.1 upstream, buffering, retries and timeouts; do not downgrade to HTTP. |
| `409` / `412` | For a job key, retry only the same request bytes. `412` means rediscover the active recipe before a new render; `409` on a download can mean the chapter is not yet ready. |
| `503`, render failed, or `job_spool_unavailable` | Respect `Retry-After`. Check occupied slots, terminal jobs, mount write access, free bytes and inodes (`df -h`, `df -i`). Health can stay ready when Save cannot write. See [Save Audio diagnostics](save-audio-diagnostics.md). |
| Sync returns `507 sync_storage_full` | Check the owner store, including rotated segments and the [per-owner limit](reader-api-v1.md#opt-in-cross-device-metadata-sync---sync-state-dir). Preserve the complete history; don't delete journal files to free room. |
| OPDS returns `410`; chapter job returns `404` after restart | Refresh the OPDS feed if its revision or edition changed. For expired or lost Save jobs, resubmit outstanding chapters; keep verified local downloads. |
