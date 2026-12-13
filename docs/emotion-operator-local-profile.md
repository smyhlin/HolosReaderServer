# Operator-local Emotion Pacing

Emotion Pacing is an optional native server profile for an operator-provisioned model. Reader also requires an explicit user opt-in. The normal `holos-reader-server` build and its legacy API remain unchanged. The separate target `holos_reader_server_local_emotion` is omitted unless `HOLOS_BUILD_OPERATOR_LOCAL_EMOTION=ON` is explicitly selected at CMake configuration; even that binary starts with Emotion off unless the operator provides `--local-emotion-manifest <absolute canonical path>`. No startup environment variable silently opts in; the old lab-only CLI flags and endpoint are not enabled by this path.

## Candidate constraints

The local profile is intentionally a **separate** bounded process, not an in-place upgrade to an existing server. To advertise Emotion with the manifest supplied, the process needs an explicitly configured token file, numeric loopback, one synthesis CPU thread, same-model 24 kHz FP32 HolosTTS with two existing dry presets and offline enabled. It leaves Emotion unavailable with FlashSR, static stress, Triton, alternate models or plaintext private-LAN listeners. Provide trusted HTTPS ingress to the loopback listener for Reader clients. No code tries to fetch assets or publish receive addresses.

Runtime must be in one dedicated Linux cgroup v2 leaf containing only the server process, with a finite hard memory limit exactly matching the manifest (4–6 GiB), no swap, 8–64 tasks, and hardware scheduling quota at least 0.75 CPU but no more than the declared 0.75–2 CPU maximum. Provision a leaf as a service which directly execs this binary, not a shared shell/profile scope. Before loading, the cgroup needs 3,200 MiB uncharged headroom and the host 7 GiB available. After warmup and at discovery/request/Save block boundaries the cgroup still needs 512 MiB headroom, the host 4 GiB available, unchanged dedicated membership and valid limits, and no cgroup OOM event. These fail-closed initial bounds are not a production throughput/support promise. They do not prove that a co-located workload has no effect on the existing service.

A profiled server verifies exact model and tokenizer content, loads ONNX locally, and checks a real Joy and Neutral decision before enabling anything. A bad manifest, path, policy, digest, or classifier probe disables Emotion for that process. The server logs the reason and continues ordinary startup. No optional model runs in either binary when the manifest is absent. If policy fails after startup, ordinary capabilities omit Emotion and paced requests explicitly fail rather than playing unpaced. Already-completed artifacts retain their existing identity. The additional classifier stays single-flight under the existing 2 s limit; there is no model loading on a user request.

## Build and enable

Configure CMake with `-DHOLOS_BUILD_OPERATOR_LOCAL_EMOTION=ON` using the same ONNX Runtime headers as the ordinary server. Build the `holos_reader_server_local_emotion` target explicitly. Start that binary with the ordinary server arguments and `--local-emotion-manifest /absolute/path/manifest.json`. After providing the model and reviewing its exact terms, use Reader's connection check and then enable Emotion Pacing in server add-ons.

Build the Docker image with `docker build --build-arg HOLOS_BUILD_ONNX_ADDONS=ON -t holos-reader-server:addons .` and select `--entrypoint /usr/local/bin/holos-reader-server-local-emotion` when starting the container. Mount the operator files read-only and use their in-container paths in the manifest. The runtime bounds above still apply.

## Local manifest contract

Maximum 8 KiB, exact keys, duplicate keys rejected. All paths must already be absolute, canonical local regular files owned by root or the server user, not writable by group/others or underneath directories writable by other users (except sticky ancestors); prefer read-only mounts. Do not use symlinks. Entries below show the structure and real model pins, but **do not provide authorization or valid terms**.

```json
{
  "schemaVersion": 1,
  "profile": "operator-local-f16-v2",
  "source": {
    "repository": "ukr-detect/ukr-emotions-classifier",
    "revision": "8cf6200a552858dddfd7867762a16614cb9b6749",
    "licenseTag": "openrail++"
  },
  "graph": {
    "path": "/absolute/private/models/emotion-f16.onnx",
    "bytes": 1120224008,
    "sha256": "c8084d3707bf08163156d05759d63fea37d92aed199f0f3b41b9d3cbefcf5e43"
  },
  "tokenizer": {
    "path": "/absolute/private/models/tokenizer.json",
    "sha256": "b74659c780d49afad7a7b9799868f75cbd3014fb6c34956e85a793028d38094a"
  },
  "terms": {
    "path": "/absolute/private/models/authoritative-terms.txt",
    "sha256": "<exact local authoritative terms SHA-256>",
    "sourceUrl": "<authoritative HTTPS Hugging Face terms URL>",
    "operatorReviewedExactTermsForLocalUse": false
  },
  "resources": { "memoryMaxMiB": 5120, "maxCpuMilli": 1000 }
}
```

`terms` is a hash-checked local operator attestation, **not automated legal verification**. Until the original checkpoint/tokenizer's authoritative terms and use restrictions are obtained and reviewed, leave the field false and do not activate the real profile. Both pinned model cards tag OpenRAIL++, but the exact pinned file trees did not contain the operative LICENSE/Attachment A. The untouched runtime does not request the URL (only validates its scheme/host syntax). No pins permit alternative FP32/INT8 or unverified weights. No assets are linked in, packaged or uploaded.

## Reader API

After authentication, successful readiness, and verification that the active live/offline/adaptive HolosTTS catalog matches the F16 v2 voice recipes (`holos-fp32-speaker84-r4`, `holos-fp32-speaker43-r4`, and their `-vt135` adaptive offline recipes), a normal GET `/v1/capabilities` adds `emotionPreparedBlock`. It contains `emotionPreparedBlockVersion: 2`, `option: "emotion-pacing-f16-block-v2"`, `emotionRecipe: "emotion-block-f16-v2-<sha256>"`, `voiceTransitionPauseMs: 135`, PCM and bounds fields, `voices` entries with `voice`, `recipe`, `offlineRecipe`, `adaptiveOfflineRecipe`, `speaker`, and `backend`, plus `profile: "operator-local-f16-v2"`, `scope: "reader-prepared-block"`, `modelPrecision: "float16"` and `qualityLimitations: ["anger","disgust","surprise"]`. Existing on-disk operator manifests with `profile: "operator-local-f16-v1"` remain accepted for backward compatibility. There is no `experimental` key and no normal probe to the laboratory endpoint. Only then may a deliberately opted-in Reader select the exact prepared-block Play and keyed Save/Retry methods in the [verified wire contract](emotion-pacing-block-proposal.md). Client consent and user preference remain independent switches. Ordinary byte-level metadata and synthesis remain unchanged without the manifest.

This is one decision on Reader-final normalized prepared logical text per block, not local role-by-role classification. The original model's unquantized F16 weights are not FP32; the dry Holos synthesis engine remains FP32. Author-intent evaluation found 0/6 Anger and 0/6 Disgust, with weaker Surprise. Users should be told the classifier may misread emotions including these categories; the feature must not imply high accuracy. Do not silently substitute another model, reclassify raw text, or send dry PCM as paced success. No mixed add-ons, automatic whole-book batching beyond proven limits, real-telephone qualification or live service change is claimed.

## Isolated verification (no original weights in the operator variant)

The optional target and ordinary executable built, the default CMake target list excluded all Emotion targets, and seven native CTests passed. A separate transient single-process cgroup proved the actual kernel membership and limits without assets or a listener. The mocked metadata/terms-path and resource tests exercised source pins, duplicate/unknown fields, no URLs-as-paths, appending download fields, path permissions/symlinks, unreviewed/changed terms, OOM, swap, missing/unbounded controls, and changing host headroom. Fake sparse graph/tokenizer metadata was only supplied to that unit test, never loaded.

In a bounded, trusted HTTPS isolated regression, seven invalid startup choices failed without binding in the original research checkpoint; authentication returned 401; the optional executable with no manifest and ordinary executable returned byte-identical capabilities and prepared PCM. Neither exposed or negotiated Emotion without the manifest. The real pinned F16 Emotion model was not opened by this operator-variant test; earlier native and Android lab evidence remains separate. The production-shaped positive lifecycle with authoritative terms and coexistence stays to be qualified, not remotely advertised.

The change that keeps ordinary startup available after an Emotion configuration or classifier failure has had source review only.
