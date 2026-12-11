# Opt-In Cross-Device Sync Design (`HolosReader #195` / `HolosReaderServer #27`)

## 1. Issue Scope Separation

- **`HolosReader #195` (Design Decision & Client Contract):** Defines the privacy boundary, transport choice, opt-in lifecycle, edition/locator identity, tombstone semantics, and non-wall-clock conflict resolution for offline-first Android reading.
- **`HolosReaderServer #27` (Shipping Server Feature):** Implements the self-hosted `/v1/sync/*` metadata delta endpoint on `HolosReaderServer`, partitioned by owner using the `OwnerScopedStore` contract (`#22` / C11).

Both repos keep offline, single-device reading first-class: losing server connectivity or leaving sync disabled never blocks reading, bookmarking, or annotating.

## 2. Transport Evaluation: WebDAV vs. Self-Hosted Metadata Endpoint

| Dimension | WebDAV (Evaluated, Not Shipped in v1) | Self-Hosted `/v1/sync/*` Endpoint (Chosen for v1) |
| --- | --- | --- |
| Delta ordering | No server-assigned monotonic cursor; requires whole-file GET/PUT or lock gymnastics | Server-assigned monotonic `serverSeq` cursor (`GET /v1/sync/events?since=<seq>`) |
| Idempotent retries | Lost-response PUT can overwrite concurrent edits or duplicate appends | Per-event `eventId` idempotency persisted atomically; retries return `status: "duplicate"` |
| Conflict detection | Coarse ETag on whole file; forces client-side blob merging | Per-entity `baseRevision` optimistic concurrency (`status: "conflict"` + authoritative state) |
| Tombstones | Easy for stale clients to resurrect deleted records from cached blobs | Durable `op: "delete"` tombstones in the append-only delta log |
| Auth & Isolation | Separate credentials and directory setup | Reuses existing Reader Server HTTPS / confirmed private-LAN HTTP + Bearer token and C11 `OwnerScopedStore` |

**Decision:** Ship the self-hosted `/v1/sync/*` metadata endpoint on `HolosReaderServer` for v1. WebDAV remains out of scope for v1.

## 3. Exact Fields Allowed to Leave Device (Allowlist)

Only the following fields may be transmitted when sync is explicitly enabled:

| Entity | Allowed Fields |
| --- | --- |
| Envelope | `deviceId` (random per-install UUID), `deviceLabel` (non-PII model/label), `eventId` (UUID), `entityType` (`position` \| `bookmark` \| `annotation`), `syncId` (stable UUID), `bookSha256` (64-hex SHA-256 of EPUB), `editionGroupId` (stable work/title+author key), `baseRevision` (int), `op` (`upsert` \| `delete`), `clientUpdatedAtMs` (informational only) |
| Reading Position (`position`) | `locator` (`PublicationLocator` v1: `v`, `pub`, `sha`, `si`, `href`, `occ`, `bi`, `frag`, `unit: "utf16_code_unit"`, `s`, `e`, `q` <= 256 chars, `pre` <= 48 chars, `suf` <= 48 chars) |
| Bookmark (`bookmark`) | `locator` (`PublicationLocator` v1), `excerpt` (<= 256 chars) |
| Annotation / Note (`annotation`) | `kind` (`HIGHLIGHT` \| `NOTE`), `colorHex`, `noteText` (<= 8192 chars), `quote` (<= 512 chars), `locator` (`PublicationLocator` v1) |

### Strictly Excluded from Sync v1
- Raw EPUB bytes, OPF archives, cover images, or full chapter text.
- Generated TTS audio, offline WAV/.idx caches, custom enrolled voice samples, or ONNX models.
- Reading statistics (`reading_activity`, `reading_time_sec`) — explicitly separated into a future optional scope (OFF and not transmitted in v1).
- App preferences, server credentials, or device contacts/accounts.

## 4. Opt-In Settings & Disabled = 0 Requests Guarantee

- **Default state:** Sync is **OFF** on fresh install and after upgrade (and `--sync-state-dir` is OFF by default on the server).
- **Origin & token binding:** Sync opt-in (`sync_origin`) is bound to the exact saved verified server origin and token in `ReaderServerSettings`. Changing the server origin or token automatically revokes sync opt-in until the user re-enables it.
- **Disabled = 0 outgoing requests:** When sync is OFF (or server capabilities do not advertise `sync`), the Reader sync coordinator issues **zero** HTTP requests.
- **Offline resilience:** All reads and writes go to local SQLite first. Outgoing mutations are queued durably in SQLite (`sync_outbox`) and flushed only when sync is enabled and a sync run is triggered. Network errors leave local state intact and never block UI actions.

## 5. Edition Identity & Locator Occurrence

- **Primary match (same edition):** Match incoming entities to local books by `bookSha256` (`books.content_sha256`).
- **Secondary match (different edition of the same work):** When `bookSha256` does not match a local book, fall back to `editionGroupId` (derived from normalized publication title + author, or shared OPF identifier).
- **Locator resolution & repeated spine hrefs:** Reuse `PublicationLocator` (`v=1`) and `PublicationLocatorResolver` from `#187` / backup restore. `spineHref` + `hrefOccurrence` (`occ`, with `hasExplicitOccurrence = true`) disambiguates repeated spine entries pointing to the same XHTML file.

## 6. Note & Bookmark Identity

- Local SQLite autoincrement `id` and local `bookId` never cross device boundaries as authoritative keys.
- Every bookmark and annotation receives a stable client-generated UUID `syncId` and monotonic synced `revision`.
- Reading position uses a deterministic `syncId` scoped to the book's `editionGroupId` (or `bookSha256`).

## 7. Revisions, Tombstones & Idempotency

- **Server log (`serverSeq`):** Every accepted `upsert` or `delete` appends an immutable event with a strictly increasing `serverSeq` (`1, 2, 3, ...`) and is persisted atomically to disk (`0700` dirs, `0600` files, `.pending` -> `fsync` -> `rename`, `O_NOFOLLOW`) before returning HTTP `200`.
- **Per-entity revisions (`revision`):** Each entity starts at `revision = 0` and increments by `1` on every applied `upsert` or `delete`.
- **Tombstones:** Deleting a bookmark or note writes an `op: "delete"` event with `baseRevision`. The server persists `deleted: true` at `revision + 1` and retains the tombstone in the delta log so stale/offline clients always observe the deletion instead of resurrecting the note.
- **Lost-response idempotency (`eventId`):** Retrying a lost-response `POST /v1/sync/events` with the same `eventId` returns `status: "duplicate"` with the original `serverSeq` and `revision` without mutating state.

## 8. Conflict Resolution Without Wall-Clock Auto-Win

Client clocks can be skewed by hours or days. `clientUpdatedAtMs` is stored strictly for human display and **never** decides conflict winners.

1. **Causal check (`baseRevision` vs. server `revision`):**
   - `baseRevision == currentRevision`: Fast-forward apply (`status: "applied"`, `revision = currentRevision + 1`).
   - `baseRevision < currentRevision`: Concurrent edit detected (`status: "conflict"`). The server does **not** overwrite the newer revision based on timestamps; it returns the current authoritative `serverEntity` and `revision` alongside the conflict status.
2. **Reading position conflicts:** Never auto-jump backward on conflict; surface both local and remote positions with device label and timestamp for explicit user choice.
3. **Bookmark & annotation conflicts:** Preserve conflicting offline edits explicitly (`SyncEntityConflict`) rather than letting clock skew overwrite or silently resurrect deleted items.

## 9. Privacy & Owner Isolation Scope

- Compatible with C11's `OwnerScopedStore` layout: `<sync_state_dir>/owners/<owner_id>/sync/` (`0700` directories, `0600` files, `O_NOFOLLOW`, atomic `.pending` -> `.json` writes, monotonic `.generation`).
- Single-owner default uses `deployment-owner-v1`; multi-owner deployments partition strictly by immutable `owner_id` so unrelated accounts can never read or mutate each other's sync state.
- Server logs and diagnostics never emit note text, quotes, excerpts, or bearer tokens.
