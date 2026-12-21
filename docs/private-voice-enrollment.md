# Private Holos voice enrollment v1

Enrollment is opt-in and disabled until the server is configured with both `HOLOS_VOICE_ENCODER_ASSETS` and `HOLOS_PRIVATE_VOICE_STORE`. Use Holos with the CPU or `triton-cuda` backend, prepared adaptive voices, offline jobs, a bearer-token file, and a loopback listener behind trusted private HTTPS. Private LAN HTTP is ineligible. Use a read-only model mount and an existing writable 0700 state directory owned by the server UID. The state directory must be dedicated to this installation and mounted persistently if it runs in a container.

By default, the installation and its single bearer credential form one owner (`deployment-owner-v1`). All devices sharing that credential can list, use, and delete the same voices. An operator credential rotation grants the new bearer credential access to the same installation. Reader resets its verified selection and sample transfer when its saved endpoint or credential changes.

For shared multi-owner deployments, opt in with `--owners-file` (`HOLOS_OWNERS_FILE`). Each configured owner receives an immutable `id`, role (`owner` or `operator`), independent bearer token(s), and optional quotas (`maxPrivateVoices`, `maxActiveJobs`). Private voice records, catalog generations, live synthesis voice lookup, offline jobs, cached artifacts, and idempotency keys are strictly partitioned by canonical owner ID (never by display name). Operator credentials can read sanitized `/v1/diagnostics/timings` and `/v1/diagnostics/models`, while regular `owner` credentials receive `403 operator_role_required`; operator credentials still cannot access other owners' private voices or jobs. Migrate an existing single-owner voice store into an owner-partitioned directory with `holos-reader-server --migrate-voice-store <dir> --migrate-owner <owner-id>`.

## Model and audio contract

Use the [Reader release Voice Encoder](https://github.com/smyhlin/HolosReader/releases/tag/onnx-addons-v1), `voice_encoder.onnx`, with 97,359,300 bytes and SHA-256 `31c2cd3a8b9d7849b7fd9c485f28b469148a71db4ee01362d93e720f5a881fc1`. The [upstream Voice Encoder checkpoint](https://huggingface.co/patriotyk/HolosTTS/blob/5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f/voice_encoder.pt) at `5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f` has SHA-256 `81d6134dbfe105131d908333f5132a01c471e80d9070f5f381745eabdd48fe74` and the upstream package includes the [MIT license](https://huggingface.co/patriotyk/HolosTTS/blob/5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f/LICENSE). The Reader release card documents the quantized derivative and its waveform parity. The old in-tree Android exporter does not reproduce this artifact from the checkpoint's state dictionary. Stage the exact pinned release graph and keep the model and notice outside the server source and CI outputs.

The graph accepts float `audio[1,samples]` at 24 kHz and returns float `style[1,256]`. WAV samples are scaled by 32768 and linearly resampled. The server requires finite output and normalizes it to unit L2 norm before passing the same float tensor shape used for Holos presets. The server accepts RIFF mono uncompressed PCM16, 8–96 kHz, 1–15 seconds and up to 3 MiB. This is a stricter contract than Reader's local clone path, which downmixes PCM16 channels, reads up to 16 MiB, requires one second after resampling and clips excess samples to 15 seconds. Local settings recommend a 5–15 second recording.

## Wire operations

All routes are authenticated. Request capabilities with `X-Holos-Voice-Enrollment: 1`. A ready profile has `voiceEnrollment.version=1`, `ownerScope=deployment-owner-v1` (or `multi-owner-v1` with `ownerId` when `--owners-file` is active), per-owner `catalogGeneration`, the concrete WAV limits, and its enrollment, listing and deletion operations. Private voices appear in the prepared catalogs for eligible Play and Save operations for the authenticated owner only. Older clients keep the preset catalogs.

| Method and path | Behavior |
| --- | --- |
| `PUT /v1/voice-enrollments/{key}` | Send the exact WAV as `audio/wav` with a 32-character lowercase hex idempotency key. Returns a stable `id` and its Holos model. An identical request repeats the receipt, altered bytes return 409, and retrying an enrollment whose voice was deleted returns 410. |
| `GET /v1/private-voices` | Lists the installation's current private Holos IDs. |
| `DELETE /v1/private-voices/{id}` | Removes the voice and vector. An identical delete is idempotent. New synthesis or Save requests using the unavailable ID return `private_voice_unavailable`. Already admitted operations keep their exact shared vector and can finish. Prior job Retry returns the original receipt while the job is retained. |

The service admits one encoder operation at a time and defaults to up to **8 active private voices per owner**. In `--owners-file` (`HOLOS_OWNERS_FILE`) multi-owner deployments, each owner entry can override that default with `maxPrivateVoices` (inclusive range **1 through 64**; omit it to keep the default of 8). Completed records are published atomically and survive restart.

**Quota and concurrency responses:**
- `409 private_voice_limit`: the authenticated owner has reached their configured active private voice quota (default 8, or `maxPrivateVoices` between 1 and 64). Removing an active voice frees a slot immediately. Retrying an already-enrolled `PUT /v1/voice-enrollments/{key}` with identical WAV bytes reuses the existing receipt without consuming another slot.
- `409 voice_enrollment_conflict`: the same 32-hex idempotency key was reused with different WAV bytes (or while conflicting with an existing key record).
- `503 voice_encoder_busy`: the single in-process voice encoder slot is currently busy with another enrollment; retry after backoff.

Example multi-owner configuration with non-default `maxPrivateVoices` overrides:
```json
{
  "version": 1,
  "owners": [
    {"id": "owner-a", "role": "owner", "token": "<64-hex-token-a>", "maxPrivateVoices": 1},
    {"id": "owner-b", "role": "owner", "token": "<64-hex-token-b>", "maxPrivateVoices": 9}
  ]
}
``` A cancelled connection detected before publication leaves no catalog entry. A lost response after publication is recoverable with the same idempotency key. Original WAV bytes are used only in memory and are never retained by the service. The private store contains embeddings and minimal metadata, including a digest for idempotency. The deletion record retains metadata for retry and omits the embedding. Exclude this directory from application logs, Git, CI, and shared backups.

Use the per-operation catalog version, stable ID and exact recipe in ordinary single-voice and adaptive role requests. Standard prepared playback uses 24 kHz for a private Holos voice. It can also join a 48 kHz mixed plan with Supertonic. If FlashSR is provisioned, it can use the 48 kHz FlashSR Holos profile in either plan. Contextual Stress and paragraph Dynamic Emotions use their existing prepared paths. The aggregate offline catalog recipe remains stable as private voices appear and disappear. It is supplemented by the precise per-segment voice recipe and plan digest. A changed or missing voice never falls back to a preset.

Switching between CPU Holos FP32 and INT8 preserves the enrollment ID but changes its live and offline recipes, including FlashSR. Refresh capabilities before issuing new requests. A stale recipe returns `412 recipe_changed`; keep previous downloads as older audio.
