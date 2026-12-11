# External Storage Evaluation for Server EPUBs and Generated Audio

**Issue:** `HolosReaderServer #31`  
**Base revision:** `8a048cadec13c616e686b4fabe21c6751a3d9002` (`dev`)  
**Decision:** **Keep local POSIX storage as the default.** If operator-selected external storage is implemented in a future milestone, adopt **S3-compatible object storage** first (using explicit two-phase promotion with `chapter.wav.ready` published last), treat **WebDAV** as a secondary option for self-hosted NAS setups, and keep service-specific **Dropbox / Google Drive** connectors deferred as separate optional adapters.

## 1. Current Local Storage Contract

The current server (`native/src/chapter.hpp` and `native/src/jobs.hpp`) enforces a strict atomic publication contract on a private process-owned spool directory (`$TMPDIR/holos-chapters-XXXXXX`):

1. **Staging writes use `.part` files:** `ChapterWriter` writes `chapter.wav.part` (or `chapter.ogg.part`), `chapter.wav.idx.part`, optional `chapter.wav.timing.v1.json.part`, and `chapter.wav.ready.part` inside an owner-only (`0700`) generation directory.
2. **Atomic promotion order:** `ChapterWriter::publish()` flushes and closes the media and index files, writes `chapter.wav.ready.part` (`version=2`, `sampleRate`, `dataBytes`, `blockCount`, plus Ogg Opus hashes when enabled), renames the payload/index/timing files into their canonical names, and renames `chapter.wav.ready.part` -> `chapter.wav.ready` **last**.
3. **Receipts and identity:** `Jobs::run()` computes SHA-256 digests and exact byte lengths for every published artifact (`measure_artifact`), and `GET /v1/jobs/{id}/chapters/{ch}/{name}` emits `X-Holos-Content-SHA256` alongside exact `Content-Length`.
4. **Reader isolation during expiry/deletion:** `Jobs::DownloadLease` pins the `std::shared_ptr<Job>` while an HTTP download is active so deleting or expiring a job never unlinks files out from under an in-flight reader.
5. **Cleanup and retention:** Terminal jobs expire after 15 minutes (`Jobs::retention`), `~Jobs()` cancels active renders and removes `holos-chapters-*` on graceful `SIGTERM`, and server restarts start with an empty in-memory catalog while Reader's already-downloaded local cache remains playable offline.

## 2. Backend Evaluation Matrix

| Criterion | Local POSIX Spool (Default) | S3-Compatible Object Storage (Candidate #1) | WebDAV (Candidate #2) | Dropbox / Google Drive (Deferred Optional) |
| --- | --- | --- | --- | --- |
| Atomic visibility rule | `rename(2)` with `chapter.wav.ready` promoted last | Two-phase `PUT`: upload audio, `.idx`, timing sidecar, then `PUT chapter.wav.ready` last (strong read-after-write consistency on modern S3/MinIO) | `PUT` to `.part` + `MOVE` (if server supports atomic `MOVE`) or two-phase `PUT` with `chapter.wav.ready` last | Provider-specific APIs, non-uniform consistency, OAuth refresh lifecycle |
| Owner & generation scoping | `owners/<owner_id>/...` (`0700` dirs) | Key prefix `owners/<owner_id>/generations/<gen>/chapters/<ch>/...` with IAM/prefix policy | Collection path `/owners/<owner_id>/generations/<gen>/chapters/<ch>/` | App-folder / shared-drive ACLs vary by vendor |
| Partial-artifact safety | `.part` never served; `ready` absent until complete | Reader/server ignores any prefix lacking valid `chapter.wav.ready` matching exact lengths/SHA-256 | Same `ready`-last rule; avoid relying on partial `MKCOL`/`MOVE` atomicity across heterogeneous servers | Requires provider-specific upload session commit + ready-marker verification |
| Concurrency (old reader vs writer) | `DownloadLease` keeps open unlinked/pinned files valid | Immutable generation-scoped keys (`<gen>`) eliminate overwrite races; old readers finish against immutable objects | Immutable generation-scoped paths avoid in-place overwrite races | Rate limits and eventual consistency complicate concurrent readers |
| Quota & error semantics | `ENOSPC` / `EDQUOT` / `EFBIG` -> `artifact_write_failed` | HTTP `507` / `QuotaExceeded` / `SlowDown` (`503`) with bounded backoff | HTTP `507 Insufficient Storage` / `423 Locked` / `503` | Proprietary quota errors and aggressive per-app rate limits |
| Credential boundary | Host filesystem ACLs only | Env/secret-file credentials (`HOLOS_STORAGE_CREDENTIAL_FILE`); never written to artifacts, `.ready`, or job logs | Env/secret-file credentials; TLS required | OAuth token vault + refresh rotation |
| Operational overhead | Zero external services | Requires MinIO/Ceph/R2/S3 bucket + TLS + lifecycle expiry rule | Moderate (Nextcloud/Apache/Caddy WebDAV); wide server-quirk matrix | High (vendor SDKs, OAuth consent, review policies) |

### Key Architectural Rules for Any External Backend

- **Immutable generation keys:** Never overwrite an existing generation in place. Key layout must be `owners/<owner_id>/generations/<generation_id>/chapters/<chapter_id>/{chapter.wav,chapter.wav.idx,chapter.wav.timing.v1.json,chapter.wav.ready}`.
- **Visibility barrier (`chapter.wav.ready` last):** A chapter is visible for serving or client download **only** when `chapter.wav.ready` exists, parses as `version=2`, and its declared `dataBytes` / `blockCount` (and SHA-256 receipts) match the accompanying payload and index. Any remote prefix missing `chapter.wav.ready` is treated as incomplete/unready and eligible for garbage collection.
- **Credentials outside artifacts and logs:** Storage endpoints, access keys, bearer tokens, and presigned URLs must never appear in `chapter.wav.ready`, `chapter.wav.idx`, `chapter.wav.timing.v1.json`, `/v1/jobs/*` responses, or server logs.
- **Timeouts, retries, and stale/unavailable storage:** Bounded per-request connect/read/write timeouts (e.g., 10 s connect, 30 s stall timeout) with exponential backoff (max 3 retries on idempotent `PUT`/`GET` for `429`/`503`/transient socket errors). Persistent unavailability fails the job cleanly (`job_spool_unavailable` / `artifact_write_failed`) without degrading `/healthz` for live synthesis or corrupting existing offline chapters in Reader.
- **Migration back to local storage:** Because every artifact is self-describing (`chapter.wav`, `chapter.wav.idx`, `chapter.wav.ready`) with canonical SHA-256 digests, migrating back to local storage is a deterministic copy + SHA-256 verification per generation directory with zero transcoding or format conversion.

## 3. Empirical Verification (Bounded Synthetic Private Staging Volume)

Executed via [`native/tests/external_storage_eval.py`](../native/tests/external_storage_eval.py) against the real `holos-reader-server` Release binary (`dev` `8a048ca`, `ort-cpu` 1.32.0, pinned HolosTTS FP32 `holos-fp32-speaker84-r4`) inside an isolated private staging root (`/mnt/EVO870/holos-atomic-iv/spools/C18/ext_storage_eval/`):

| Scenario | Observed Result | Verdict |
| --- | --- | --- |
| **Local spool vs candidate staging volume SHA-256 parity** | Both produced identical `chapter.wav` (`303,884 B`, SHA-256 `2a438a15432177ed5adcfe4147cac72844f16b65c6aaa633d8e260786b398f63`), `chapter.wav.idx` (`24 B`, `9035c76304cda0e2dc2e616ad6384bb6d78a2a4d884f468e54bb8fbdac8ca4b7`), and `chapter.wav.ready` (`57 B`, `0368f6bb1917752485b9342ecac7f1443dc433259a337fa75ebea80f032351f3`). `0` `.part` files left after publish. | PASS |
| **Atomic publish & partial remote upload rejection** | Loopback HTTP staging adapter received `chapter.wav` (`201`) and `chapter.wav.idx` (`201`) without `chapter.wav.ready`; offline validator rejected the incomplete directory (`missing_ready_marker`). After `PUT chapter.wav.ready` (`201`), validator accepted (`ok`). | PASS |
| **Old reader vs concurrent writer** | Throttled reader opened `GET /v1/jobs/<old>/chapters/3/chapter.wav`; `DELETE /v1/jobs/<old>` returned `202` and a new writer job ran concurrently. Old reader completed all `303,884 B` (`200`, exact SHA-256 match) while new writer reached `ready` with exact SHA-256 match. | PASS |
| **Failure during write & retry recovery** | Active spool root set read-only (`0500`) -> `PUT` returned `503 {"error":"job_spool_unavailable"}` while `/healthz` stayed `200`. Restoring `0700` allowed immediate retry to reach `ready` with exact SHA-256 parity. | PASS |
| **In-flight cancellation** | Multi-block render `PUT` (`202`) followed by mid-render `DELETE` (`202`) settled at `state=cancelled`; subsequent `GET .../chapter.wav.ready` returned `409`. | PASS |
| **Restart, cleanup & Reader offline cache** | Graceful `SIGTERM` exited `0` with `0` leftover `holos-chapters-*` directories. After server restart, old job lookup returned `404`, while the previously downloaded client cache directory validated (`version=2`, exact `303,884 B` WAV SHA-256 match) for offline playback. | PASS |
| **Quota exhaustion (local & remote)** | Local `RLIMIT_FSIZE=65536` (with `SIGXFSZ` ignored to model `EFBIG`/`ENOSPC`/`EDQUOT`) failed the job cleanly (`state=failed`, `0` ready markers, `/healthz=200`). Remote staging store enforced tight quota with `507 Insufficient Storage` and recovered after quota headroom was restored. | PASS |
| **Multi-owner isolation, migrate-back & credential hygiene** | Cross-owner `GET` (`owner-beta` -> `owners/owner-alpha/...`) returned `403`. Migrating `owner-alpha`'s artifacts back to local storage matched all 3 core SHA-256 digests (`100%`). Zero bearer tokens or secrets appeared in artifacts or job JSON. | PASS |

### Operational Gotcha Observed During Quota Testing

Under Linux, enforcing `RLIMIT_FSIZE` on a server process whose `SIGXFSZ` disposition is still `SIG_DFL` causes the kernel to terminate the process on the first oversized write rather than returning `EFBIG` to `std::ofstream`. Even in that abrupt crash case, no `chapter.wav.ready` is promoted (only `.part` files remain in the abandoned `holos-chapters-*` directory). Operators enforcing hard filesystem quotas should prefer filesystem/volume quotas (`ENOSPC`/`EDQUOT`) or ensure `SIGXFSZ` is ignored so the gateway returns a clean `failed` job state while keeping live playback available.

## 4. Recommendation

1. **Default remains local POSIX storage** (`TMPDIR` on a dedicated private volume, not RAM-backed `tmpfs` for multi-GiB libraries).
2. **Phase 1 external backend (when needed):** Implement an **S3-compatible** artifact store adapter behind a narrow C++ storage interface using owner-scoped immutable generation prefixes and `chapter.wav.ready`-last promotion, keeping local staging for active `ChapterWriter` encoding before upload.
3. **Phase 2 optional backend:** Add **WebDAV** only after S3-compatible semantics are proven in production, using the same `ready`-last visibility rule (never assuming atomic cross-directory `MOVE`).
4. **Defer vendor-specific connectors:** Keep Dropbox and Google Drive outside the core server binary (or as optional out-of-process sync tools) to avoid OAuth token storage and vendor API churn inside the native gateway.
