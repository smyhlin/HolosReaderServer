# Multi-Machine Workers Evaluation

**Issue:** `HolosReaderServer #34`  
**Base revision:** `8a048cadec13c616e686b4fabe21c6751a3d9002` (`dev`)  
**Decision:** **NO-GO for current single-home-server deployments.** Keep the single-process native gateway (direct CPU or local single-host NVIDIA Triton GPU) as the default and only supported production topology until a real deployment crosses the quantitative trigger thresholds in Section 2. If a future multi-tenant or fleet deployment exceeds those thresholds, adopt **NATS JetStream** (work-queue stream with explicit acks, redelivery leases, and subject-level priority) paired with **S3-compatible two-phase storage** (`docs/external-storage-evaluation.md`).

## 1. Single-Host Baseline Evidence (`#21` / B16)

All capacity calculations below are grounded in the verified `#21` (`B16`) single-host benchmarks on HomePC (AMD Ryzen 7 5800X3D + NVIDIA GeForce RTX 5090 32 GB, pinned synthetic 431-character Ukrainian passage = **30.53 s** of 24 kHz mono PCM16 audio):

| Backend (`HolosTTS` `holos-fp32-speaker84-r4`) | Warm 1st PCM p50 / p95 | Warm Render p50 / p95 | Warm RTF p50 | Isolated Save Ready p50 | `c=2` Live+Save Pair Wall p50 / p95 | Gateway Peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `ort-cpu` (4 live T / 1 offline T) | 228.85 / 245.62 ms | 7,877.88 / 8,462.17 ms | **0.26** | 16,507.65 ms | 17,192.24 / 17,794.73 ms | 1,521,100 KiB (~1.45 GiB) |
| `triton-ort-cuda` (singleton) | 58.21 / 60.79 ms | 445.05 / 458.46 ms | **0.01** (`~0.0146`) | 480.50 ms | 653.51 / 656.69 ms | 27,312 KiB (~26.7 MiB; Triton 1.73 GiB) |
| `triton-ort-cuda-batch` (batch-2) | 74.49 / 82.23 ms | 567.71 / 589.35 ms | **0.02** (`~0.0186`) | 696.70 ms | 1,686.81 / 2,256.62 ms | 28,076 KiB (~27.4 MiB; Triton 1.63 GiB) |

Additional `#21` (`B16`) verified operational limits on `dev`:
- **Admission caps:** 1 concurrent live synthesis slot (`503` on 2nd), 4 active/queued Save Audio jobs (`503` on 5th), 2 concurrent artifact download slots (`503 downloads_busy` on 3rd).
- **Slow delivery (>120 s):** Continuously progressing unbuffered TCP transfer completed in **`125.929 s`** (`1,485,644 B`, exact SHA-256 match); stalled readers time out cleanly at **`10.02 s`** (`io_timeout=10s`) and release slots.
- **Expiry while worker is busy:** Verified via `run_fake_clock_expiry_while_worker_busy()` (`native/tests/jobs_expiry_test.cpp`): `lookup()` and `create()` reap expired terminal jobs (15-minute retention) immediately even while the offline worker thread is blocked on a long render, while `DownloadLease` keeps already-admitted downloads alive on disk until release.

## 2. Derived Capacity Thresholds

From the measured RTF and concurrency numbers:

| Metric | Direct CPU (`ort-cpu`, 4T) | Local GPU (`triton-ort-cuda` singleton, RTX 5090) |
| --- | ---: | ---: |
| Sustained single-stream throughput (`1 / RTF`) | **~3.85× real-time** (~3.85 audio-hours/hr) | **~68.6× real-time** (~68.6 audio-hours/hr; `30.53 s / 0.445 s`) |
| Typical 10-hour audiobook Save wall time (single offline worker) | ~2.60 hours (at 4T) to ~5.4 hours (1 offline T: `16.5 s` / `30.53 s` ≈ `0.54` RTF) | **~9.4 minutes** (`10 h × 0.4805 / 30.53`) |
| Concurrent Live Play + Save Audio impact | `c=2` pair wall **17.19 s**; 1 live slot + 1 offline worker saturates a consumer desktop CPU | `c=2` pair wall **0.65 s** (26× faster than CPU); negligible live TTFP impact (58 ms p50) |
| Practical simultaneous active users per host | **1–2** (1 Live + 1 background Save) | **10–25+** bursty readers (bounded by gateway slot caps & network I/O, not GPU compute) |

### Quantitative Go/No-Go Trigger Thresholds

Multi-machine distribution introduces network serialization, broker operations, shared object storage, lease fencing, and distributed observability. It is **not justified** unless an operator consistently exceeds **at least two** of the following sustained triggers:

1. **Sustained offline queue backlog:** Median Save Audio queue wait exceeds **5 minutes** or >**40 audio-hours/hour** sustained offline demand (exceeding a single mid/high-end GPU host's ~68 audio-hours/hr headroom with live safety margin).
2. **Live concurrency beyond single-host slot/GPU envelope:** Sustained **>4 concurrent live readers** (or >2 concurrent live readers on CPU-only hardware) where p95 first-PCM latency exceeds **500 ms** due to compute contention rather than admission policy.
3. **High-availability / zero-downtime requirement:** Operator requires surviving a single worker host crash without losing queued Save Audio jobs (the single-process gateway intentionally resets its in-memory job catalog on restart).
4. **Multi-owner isolation at scale:** Fleet-scale multi-tenant storage (>100 GiB active audio cache across distinct owners) exceeding a single host's local spool volume.

## 3. Queue & Broker Comparison (Future Reference Architecture)

If a deployment crosses the thresholds above, the gateway (stateless HTTP/API edge) should remain separate from stateless synthesis workers, coordinated by a durable broker and shared artifact store (`#31`):

| Requirement | NATS JetStream (Recommended if Go) | Redis Streams (`XADD`/`XREADGROUP`) | PostgreSQL (`SKIP LOCKED`) |
| --- | --- | --- | --- |
| Lease & redelivery (`AckWait`) | Native per-message `AckWait` + `InProgress` heartbeats + `MaxDeliver` | `XAUTOCLAIM` on idle PEL entries; requires manual heartbeat renewal | Lease column + sweeper query; higher write amplification |
| Cancellation propagation | Native core NATS pub/sub cancel subject (`cancel.<job_id>`) with sub-ms fan-out | Redis Pub/Sub alongside Streams (two mechanisms) | Polling or `LISTEN/NOTIFY` |
| Priority (Live vs Offline) | Separate subjects (`jobs.live` / `jobs.offline`) or keep Live direct-to-GPU and queue only Offline Save | Separate streams (`stream:live`, `stream:offline`) polled in priority order | `ORDER BY priority, created_at` |
| Exact Retry & idempotency | `Nats-Msg-Id` deduplication window + generation-keyed metadata store | External idempotency key (`SET NX`) required | Native `UNIQUE(owner_id, job_id)` + payload hash check |
| Operational footprint | Single static Go binary, built-in Raft clustering, low RAM | Single binary, requires Sentinel/Cluster for HA + AOF tuning | Heavy if not already deployed, great if Postgres is already present |

**Broker choice (if triggered):** **NATS JetStream** for Save Audio job dispatch, while keeping **Live Play** on a direct low-latency path (dedicated GPU pool or priority lane) so offline bursts never starve Live first-PCM latency.

## 4. Failure Assumptions, Fencing & Recovery Implications

1. **Worker crash & redelivery:** A worker holding a chapter lease must renew heartbeats (`InProgress`) periodically. If it dies, the broker redelivers the chapter after `AckWait` (e.g., 30 s) to another worker.
2. **Duplicate work cannot corrupt a committed artifact:** Every chapter writes to a unique worker-attempt prefix or verifies generation immutability before promoting `chapter.wav.ready`. Using conditional `PUT` (`If-None-Match: *` on S3-compatible storage) for `chapter.wav.ready` guarantees that a stalled/duplicate worker **cannot overwrite** an already-committed ready artifact.
3. **Per-job ordering & exact Retry:** Each job's immutable `recipe`, `fingerprint` (SHA-256 of canonical request bytes), `owner_id`, and `generation_id` live in a small authoritative job-state record. Identical `PUT /v1/jobs/{id}` returns `202` without re-enqueuing; mutated bytes with the same ID return `409`. Workers execute chapters independently, while the gateway exposes per-chapter `ready` flags in canonical chapter order.
4. **Shared model identity:** Workers advertise their exact model recipe (`holos-fp32-speaker84-r4`, `supertonic-3-F1`, etc.) and subscribe only to matching recipe subjects so heterogeneous CPU/GPU workers never mix incompatible model revisions within one job.
5. **Cancellation & backpressure:** `DELETE /v1/jobs/{id}` marks the job `cancelled` in the state store and publishes a cancel signal; workers check cancellation between inference windows (matching current `PcmSink` behavior) and abort before promoting `chapter.wav.ready`. Admission rejects new jobs with `503` when queue depth exceeds the configured fleet watermark.
6. **Slow clients:** Artifact downloads stream directly from the gateway (or via short-lived gateway-proxied streams from shared object storage) with `DownloadLease`/object retention decoupled from worker threads, preserving the >120 s continuous-progress guarantee verified in `#21`.

## 5. Final Go/No-Go Decision

- **Current decision: NO-GO.** A single RTX 5090 host already delivers **~68.6× real-time** (`0.01` RTF, `c=2` Live+Save in `653.5 ms`, `27 MiB` gateway RSS) and a single 4-thread desktop CPU delivers **~3.85× real-time** (`0.26` RTF) with zero broker or distributed-storage complexity.
- **Keep single-process mode permanently supported:** Even if distributed mode is added later for multi-tenant deployments, the single-process local-spool mode must remain the zero-dependency default for home operators.
