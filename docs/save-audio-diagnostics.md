# Save Audio diagnostics for #142

The handset report showed generic Retry and no published files. This symptom alone cannot locate the failure. Reader wraps preparation, submission, polling, downloading, and publication in one UI result and normally presents the same message. Staging is cleaned on failure, and a submitted job is released on exit. Missing artifacts therefore cannot establish whether the server received a job.

An isolated Android reproduction confirmed a poll incompatibility at 1.10×: older gateway builds echo `1.100000023841858`, the requested speed rounded to float32 for inference and then widened in the JSON status. The gateway now preserves the validated requested speed for status and casts to float32 only when invoking inference. Readers that support prior builds should compare finite speed at inference precision while keeping the request digest and other receipts exact. This reproduces one concrete failure path; it does not establish that the original handset attempt hit that path.

A local server change adds an optional `failureCode` to authenticated status for failed jobs. Codes identify a bounded stage or condition: `stage_unavailable`, `synthesis_failed`, `no_speech`, `output_limit`, `artifact_write_failed`, or `artifact_publish_failed`. Older servers may omit it. A failed chapter remains unavailable. A Reader may map known codes to localized messages and treat unknown codes as generic failure. Do not surface arbitrary server strings as text or log exception bodies.

Every requested speech segment must produce PCM. A silent segment fails the chapter with `no_speech`, even if other segments produced audio. Earlier completed chapters remain downloadable.

With `--timing-diagnostics`, storage failures report `deliveryStatus=failed` and a bounded `failureStage` (`spool`, `staging`, `writing`, `publication`, or `receipt`). A staging fault before inference leaves `synthesisStatus=not_started`; failed publication after completed inference preserves `synthesisStatus=succeeded`. The `spooledBytes` counter sums published WAV or Ogg, index, ready and optional timing file lengths for retained completed chapters, including those of partially completed jobs. It excludes staging files, purged jobs and filesystem overhead.

For a safe synthetic reproduction, distinguish these checkpoints in Reader:

| Phase | Safe diagnostic fields |
| --- | --- |
| Prepare | Phase, capability version, normalized request byte count, block and segment counts, advertised limits, bounded local error category |
| Submit | HTTP status and a locally mapped allowlisted error category. Keep size rejection and recipe mismatch distinct from retryable transport errors. |
| Poll | Queued/rendering/terminal state, completed and total counts, elapsed duration, allowlisted failure code |
| Download | Artifact kind, stated and received byte counts, checksum match Boolean, bounded timeout or I/O category |
| Publish | Cache validation success, fixed validation category, filesystem failure category |

Use synthetic text and disposable credentials. Exclude book text, tokens, URLs, filenames, raw exception strings and request digests from diagnostic output. Keep diagnostics scoped to the operation and off analytics.

Check local preparation against the server's advertised 2 MiB submission, 1,024-block and 16-segment limits. Distinguish an unsupported HolosTTS block that yields no speech from an inference failure. Large downloads can hit the server's 120-second connection deadline even if the Reader waits longer. An operator-configured shared temporary filesystem can run out of space before a job reaches its advertised limit. These are possible failure paths, not a diagnosis of the handset report.

Coordinate Reader error mapping and a synthetic fault fixture under [HolosReader #142](https://github.com/smyhlin/HolosReader/issues/142). Cover pre-submit rejection, terminal server failure, truncated download and cache validation failure. Preserve an existing valid downloaded chapter through each failure.
