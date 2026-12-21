# Reader API v1

This is the canonical server protocol for Holos Reader. For installation and deployment, see [operations](operations.md). The [Android client](https://github.com/smyhlin/HolosReader) owns the Reader UI, local cache and device verification.

## Transport and endpoint setup

The reader takes a user-entered HTTPS origin with a domain or IP and optional port. The same certificate and hostname validation applies over LAN, VPN and the Internet. An IP literal needs a matching IP subject alternative name and a chain trusted by the app. A DNS name that resolves privately can use a certificate for that name. Keep cleartext blocked by default. Ordinary deployments use plain HTTP only for local tests and the proxy-to-gateway hop on loopback.

See [IP-only HTTPS and opt-in LAN discovery](ip-and-lan.md) for the numeric TLS origin, DNS-SD metadata, and the separately acknowledged private-LAN HTTP exception. Never treat HTTP as a fallback for a failed HTTPS check.

Show the exact destination and obtain consent before transmitting selected book text. Store the token privately and separately from the URL. Compare scheme, host and effective port when determining whether an endpoint changed. Disable authenticated redirects, including same-origin redirects. Never forward the token or text to a changed origin or downgrade to HTTP. The server emits no redirects.

Authenticated endpoints take `Authorization: Bearer TOKEN`. Remote Reader deployments should always configure a token. An operator can start the native gateway without a token for loopback development. Save Audio requires both a token and `HOLOS_OFFLINE=1`. The connection test calls only `GET /v1/capabilities` and sends zero book text. Treat `401` as authentication failure and a missing route or unsupported integer `apiVersion` as incompatibility. Surface certificate failures separately from transport or server failures.

## Capability discovery

`GET /v1/capabilities` returns `apiVersion=1`, `maxTextCodePoints=2000`, and `live` and `offline` descriptors. Each descriptor has `voice`, `recipe`, `backend`, `sampleRate`, `channels` and `format`. The `live` descriptor also advertises `"recipePrecondition": true` when single-voice `POST /v1/synthesize` accepts an optional `recipe` precondition. A null `offline` disables the remote Save Audio action for that origin. Otherwise its descriptor also gives `cacheVersion`, `pauseMs`, `maxRequestBytes`, `maxChapters` and `maxBlocksPerChapter` and `maxSegmentsPerBlock`. Live and offline recipes can differ because the offline worker has a separate CPU engine.

If enabled, the additive [adaptive voice extension](adaptive-voice-parity.md) advertises separately verified prepared live and offline voice catalogs. Absence is not permission to downgrade an explicitly requested adaptive plan. A separately negotiated [FlashSR profile](flashsr-profile.md) can provide 48 kHz on the verified primary voice; the optional paired catalog uses the same two qualified HolosTTS presets with distinct effective 48 kHz recipes. Neither changes the default descriptors.

The initial HolosTTS configuration advertises `holos-uk`, 24,000 Hz and mono `pcm_s16le`. A server configured for Supertonic 3 advertises its selected preset such as `supertonic-3-F1` at 44,100 Hz. Use the advertised effective recipes in cache and session identity. They identify server model, assets, voice and relevant synthesis configuration. The reader also tracks speed, origin, book/chapter identity and its source-content fingerprint.

The optional [private voice enrollment contract](private-voice-enrollment.md) defines the authenticated WAV, list and delete routes, and the per-operation voice recipes.

## HTTP framing and error handling

The native gateway expects HTTP/1.1, a Host header, and one request per connection. Use UTF-8 JSON with `Content-Type: application/json` and a numeric `Content-Length` for submissions. Request streaming, request content encodings, pipelining, `Expect`, and browser `Origin` are unsupported. A proxy may accept newer HTTP versions from the client and use HTTP/1.1 upstream.

`GET /healthz` is an unauthenticated readiness check. `GET /v1/voices` lists the configured live voice and PCM format. Use capabilities for protocol negotiation. JSON errors carry an `error` string. Handle 400 for malformed input, 401 for authentication, 403 for a rejected origin or host, 404 for a missing route or job, 409 for a conflict or an unfinished artifact, 412 for a changed recipe, 413 for a size limit, 415 for a wrong media type, 422 for empty synthesis, 500 for internal failure, and 503 for capacity. Keep transport failure distinct from a clean audio stream end.

## Remote TTS

`POST /v1/synthesize` takes UTF-8 JSON with `text`, optional `voice` from the active live descriptor, optional `recipe` from the active live descriptor (when `live.recipePrecondition` is advertised as `true`), and optional numeric `speed` from 0.5 to 2.5. Defaults are the current advertised voice and speed 1. Omitting `recipe` remains backward compatible. When supplied, `recipe` must be a non-empty printable ASCII string of at most 128 bytes without whitespace (malformed values return `400 {"error":"invalid_synthesis_request"}`); it is checked against the pinned live generation executing the request, returning `412 {"error":"recipe_changed"}` with zero engine invocations if the active live recipe changed. The request limit is 16,384 bytes. Send one ordered passage or block at a time. Preserve chapter ID, block ID and playback generation in the client request context. A long block can use bounded consecutive requests associated with the same reader block. Keep the original ID for highlighting even when splitting the text.

A 200 response has `Content-Type: audio/pcm`, `X-Holos-Audio-Format: pcm_s16le`, `X-Holos-Sample-Rate`, `X-Holos-Channels` and `X-Holos-Recipe`. Compare those headers to the selected configuration. Decode the ordered binary stream as signed PCM16 little-endian. The gateway uses HTTP/1.1 chunked transfer. Transport chunk boundaries carry no application metadata and can be changed by the HTTPS proxy. Buffer an odd trailing byte until the next read. A clean completion needs successful HTTP EOF and complete sample alignment. A disconnect, partial PCM response or superseded generation cannot signal natural passage completion.

Close or cancel the request on stop, seek or generation replacement. The server checks for disconnect between inference stages or windows. Once audio has started, synthesis failure ends the stream without a successful chunk terminator. Drop pending audio and callbacks from stale generations. Reconnect from the last confirmed position using the same source coordinates. Busy responses use status 503 and `Retry-After`. Respect cancellation when waiting to retry.

Reader clients apply their Ukrainian linguistic normalization once before splitting both live text and offline blocks. For direct inputs, HolosTTS speaks remaining literal digits individually as a fallback. Send fully verbalized Ukrainian text for context-sensitive numbers, dates and units. See [frontend parity](frontend-native.md#reader-parity-and-literal-digits).

## Prepared Reader segments

An engine can opt into the `reader-prepared-v1` contract by listing it in `textModes` on the relevant capability descriptor. Negotiate live and offline independently. For live send `"textMode":"reader-prepared-v1"` alongside `text`. For Save Audio send it once inside `config`, covering every block and segment. Live replies echo the mode in `X-Holos-Text-Mode`. Job submission and status echo it as `textMode`. Verify it alongside the recipe and existing request digest. Include the mode and the Reader preprocessing revision in cache identity.

Reader owns semantic normalization and must send only the already-prepared segments on initial and retried calls. Keep the exact prepared job payload on idempotent retry. If discovery or a reply lacks the negotiated mode, report the mode as unavailable and never retry with raw book text. HolosTTS prepared input bypasses legacy digit spell-out and rejects remaining Unicode decimal digits before synthesis or queue admission. The server still applies model segmentation, phonemization, tokenization, synthesis and explicitly configured processing. An omitted mode preserves the legacy behavior. A requested unsupported mode returns `422 unsupported_text_mode`. An invalid prepared segment returns `422 invalid_prepared_text`. No prepared capability is advertised for Supertonic 3 at this checkpoint.

## Save Audio

Submit a batch with `PUT /v1/jobs/{key}`. Generate a fresh random 32-character lowercase hex key for each render. Use the advertised offline recipe; the example shows default HolosTTS on CPU. Keep the exact UTF-8 JSON bytes for safe retry and verify the server's `requestSha256` against them. Use a new key to retry failed work after preserving chapters that were already downloaded and validated.

```json
{
  "config": {"recipe": "holos-fp32-speaker84-r4", "speed": 1},
  "chapters": [
    {"id": 3, "blocks": [{"id": 2, "text": "Привіт!"}, {"id": 7, "text": "Другий абзац."}]},
    {"id": 19, "blocks": [{"id": 4, "text": "Останній абзац."}]}
  ]
}
```

Send original nonnegative 32-bit IDs in strictly increasing order within each chapter and across the submitted chapters. Include every speakable block. The current job limit is 2 MiB of JSON, 256 chapters, 1,024 blocks per chapter and 2,000 code points per synthesis input. A long block may supply an ordered `segments` array of up to 16 inputs instead of `text`. All of its segments form one indexed speech span, followed by one pause. Split large books into ordered batches, using one key per batch. A single chapter above a chapter limit needs further protocol work. The older one-chapter form uses `blocks` at the root, up to 64 blocks and 16,384 request bytes.

The server returns 202 with `id`, `requestSha256` and `recipe`. Retransmitting the same bytes with an existing key returns the same generation. A different body at that key returns 409. A changed server recipe returns 412. Rediscover capabilities and ask the user before generating a replacement with a different recipe. A 503 response means capacity is unavailable.

`GET /v1/jobs/{id}` returns the state, `completedBlocks`, `totalBlocks`, `requestSha256`, `recipe` and the validated requested `speed`. Earlier gateways can serialize the speed after float32 inference rounding; do not confuse a backward-compatible speed check with the exact request digest check. For a batch it also returns `chapters`, an ordered array of `{id,ready}` entries. Check request identity and recipe before acting on status. Chapters become downloadable one at a time, even while the next chapter is rendering. A worker rotates jobs at chapter boundaries. Terminal states are `ready`, `failed` and `cancelled`.

Download the audio artifact (`chapter.wav` by default, or `chapter.ogg` when negotiated with `config.audioFormat: "ogg_opus"`), `chapter.wav.idx`, `chapter.wav.ready`, and optional `chapter.wav.timing.v1.json` from `/v1/jobs/{id}/chapters/{chapterId}/`. The older one-chapter form serves these files directly under the job ID. Each reply carries `Content-Length` and lowercase hex `X-Holos-Content-SHA256` for its exact bytes. Read these from the same authenticated origin. Stage the triplet privately and verify each length and digest before parsing it. Reject recipe, request identity, sample rate, or block-coverage mismatches. Retry interrupted downloads from byte zero and defer publication until all files pass. Earlier valid local generations remain usable during retry.

The WAV is canonical mono PCM16. The tab-separated index records original block ID, start sample and speech sample count. The 260 ms zero pause follows each block and is excluded from speech sample counts. Validate the staged triplet with `OfflineAudioCache.validate(file, expectedIds)`, hold the reader cache lease during publication, and publish the v2 ready marker last. Resolve the local chapter cache before any network request or local TTS bootstrap during playback. Seek and highlighting use the original IDs and offsets.

`DELETE /v1/jobs/{id}` requests cancellation when running and releases a queued or terminal job. Poll after requesting cancellation of a rendering job. Earlier completed chapters remain readable until job release or expiry. A 404 after cancellation or release means the job is gone. Terminal jobs expire 15 minutes after finishing if unconsumed; an admitted download keeps the immutable artifact set retryable while active and for a bounded 5-minute grace window after disconnecting (capped at 45 minutes from job completion) unless explicitly released. Restart discards the job catalog and needs resubmission of outstanding chapters. The default worker renders one chapter at a time with one ORT CPU thread. The gateway allows two concurrent artifact downloads and retains up to four jobs in single-owner mode; multi-owner deployments have separate owner and process quotas (see [storage sizing](operations.md#storage-backups-and-upgrades)). The limits are 256 MiB PCM per chapter and 1 GiB PCM per book generation. Plan up to 172.8 MB/hour at 24 kHz or 317.52 MB/hour at 44.1 kHz, plus local staging.

## Self-hosted HTTPS

Run the C++ gateway unprivileged on `127.0.0.1:8787` with a protected `HOLOS_TOKEN_FILE`. Bind the HTTPS proxy to the intended interface. Give the reader the HTTPS origin used in the certificate. Host and firewall settings determine LAN, VPN or remote reachability. Keep Triton, its administration and its metrics on private interfaces. The HTTPS proxy should only forward the reader API and should avoid logging authorization, book content or identifiers.

The following NGINX server block forwards only v1 to the local native server. Set the certificate paths and host before use. On a VPN-only or LAN-only installation, use the matching restricted interface in the listen directive. The 2 MiB body limit covers Save Audio jobs. If enabling private voice enrollment, raise the proxy's body limit and buffer to 3 MiB for `/v1/voice-enrollments/` (keep the same upstream settings) so it can pass the full WAV size the gateway accepts.

```nginx
server {
    listen 443 ssl;
    server_name reader.example.net;
    ssl_certificate     /etc/holos/tls/fullchain.pem;
    ssl_certificate_key /etc/holos/tls/privkey.pem;
    access_log off;
    error_log /var/log/nginx/holos-error.log crit;
    client_max_body_size 2m;
    client_body_buffer_size 2m;
    location /v1/ {
        proxy_pass http://127.0.0.1:8787;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header Authorization $http_authorization;
        proxy_set_header Connection close;
        proxy_buffering off;
        proxy_read_timeout 125s;
        proxy_next_upstream off;
        gzip off;
    }
    location / { return 404; }
}
```

[NGINX HTTP proxy module](https://nginx.org/en/docs/http/ngx_http_proxy_module.html)

## Acceptance handoff

Run `native/tests/offline_http.py SERVER ASSET_DIR ORT_LIBRARY OUTPUT_DIR` with `HOLOS_TEST_HTTPS=1` for the trusted loopback fixture. It generates a local test CA and covers discovery, auth failures, bad CA, hostname mismatch, recipe mismatch, idempotent submission, ordered chapter availability, digest and length checks, queue saturation, cancellation and cache downloads. For prepared HolosTTS it exercises the Reader's keyed `PUT` and chapter-scoped download routes: repeat identical prepared bytes with the same key, reject changing the speed or omitting the mode for that key, and check original block IDs and silent pause frames in the downloaded WAV. It uses Linux seccomp to block outbound server connections before loading ORT. The deterministic 24 kHz fixture is exercised by the `chapter_fixture` CTest and preserves IDs 2 and 7, start sample 30,240 for block 7 and PCM data length 96,960 bytes.

Android acceptance remains tracked in #142. It includes the normal Remote TTS and Save Audio UI on a real trusted HTTPS LAN/VPN connection, cancellation and stale audio on seek, interrupted publication, and offline seek/highlighting with both the server and local models unavailable. The [NVIDIA CUDA backend](triton-native.md) changes backend and recipe discovery while using the same Reader API.

Run the same trusted gateway test with `HOLOS_TEST_HTTPS=ip` to exercise a literal IPv4 origin, explicit test CA, same-CA wrong IPv4 SAN, and unknown CA. The test does not change system or emulator trust.

See [Save Audio diagnostics](save-audio-diagnostics.md) for optional terminal failure codes and Reader-side troubleshooting.


## Opt-in Ogg Opus streaming & Save Audio (`audioFormat: "ogg_opus"`)

When built with `libopus` and `libogg` (`HOLOS_ENABLE_OGG_OPUS=ON`) and an eligible engine rate (`24000` or `48000` Hz), `GET /v1/capabilities` advertises `audioFormats: ["pcm_s16le", "ogg_opus"]` and `opusProfile` separately on eligible `live` and `offline` descriptors. Builds without Opus or unsupported rates (such as 44.1 kHz native Supertonic) omit `"ogg_opus"` and return `422 {"error":"unsupported_audio_format"}`.

### Live playback (`POST /v1/synthesize`)
- **Request**: Accepts optional `"audioFormat": "pcm_s16le" | "ogg_opus"` (default `"pcm_s16le"`).
- **Response headers**: `Content-Type: audio/ogg; codecs=opus`, `X-Holos-Audio-Format: ogg_opus`, `X-Holos-Sample-Rate` (encoder input rate: `24000` or `48000` Hz), `X-Holos-Channels: 1`.

### Offline Save Audio (`PUT /v1/jobs/{key}` / `POST /v1/jobs`)
- **Default**: Omitting `config.audioFormat` (or sending `"pcm_s16le"`) produces canonical PCM16 `chapter.wav`.
- **Compressed opt-in**: Send `"audioFormat": "ogg_opus"` inside `config`:
  ```json
  {
    "config": {"recipe": "holos-fp32-speaker84-r4", "speed": 1.0, "audioFormat": "ogg_opus"},
    "chapters": [{"id": 1, "blocks": [{"id": 1, "text": "Привіт!"}]}]
  }
  ```
- **Idempotency & receipts**: The `202` submit receipt and `GET /v1/jobs/{id}` status echo `"audioFormat": "ogg_opus"`. Retransmitting identical bytes to the same key returns the existing generation; changing `audioFormat` for the same key returns `409`.
- **Artifacts & manifest verification**: Compressed jobs serve `chapter.ogg`, `chapter.wav.idx`, `chapter.wav.ready`, and optional `chapter.wav.timing.v1.json`. `chapter.wav.ready` (v2) records `sampleRate`, `dataBytes`, `blockCount`, `audioFormat=ogg_opus`, `audioFile=chapter.ogg`, `audioBytes`, `audioSha256`, `indexBytes`, `indexSha256`, and `preSkip48k`. Clients verify `Content-Length` and `X-Holos-Content-SHA256` for each file against `chapter.wav.ready` before decoding.
- **Sample rates & timeline (RFC 7845)**: Encoded Opus presentation runs at mono `48000` Hz with `preSkip48k` stripped and trailing padding trimmed at the EOS `granulepos` (`presented_frames_48k = final_granulepos - preSkip48k`). Both `chapter.wav.idx` and `chapter.wav.timing.v1.json` (plus `ready.sampleRate` and `ready.dataBytes`) remain in the job's canonical source PCM frame domain (`24000` or `48000` Hz), so clients decode `chapter.ogg` back to `ready.sampleRate` before cache publication.

## Versioned narration timing contract (`timing` v1)

`GET /v1/capabilities` advertises an additive `timing` object separately on each `live` (Play) and `offline` (Save Audio) descriptor so clients can distinguish verified live and offline timing granularity without breaking existing v1/v2 clients or Retry identity:

- `version`: `1`
- `granularity`: `"block"`, `"sentence"`, or `"word"`. Both Live Play and Offline Save advertise `"sentence"` on HolosTTS profiles (24 kHz PCM/Opus, 48 kHz FlashSR PCM/Opus, mixed `Pcm48Engine` voices, and adaptive Holos voices), derived from exact `SpeechModel` speech-span synthesis boundaries (excluding inter-span pauses, explicit `breakMs` silences, and trailing 260 ms offline block pauses), and `"block"` on Supertonic 3 (scalar block duration only). Verified `"word"` alignment requires an independent forced aligner or verified word-level runtime emission and remains unadvertised until qualified. Older servers omitting `timing` default to `"block"`.
- `coordinateSpace`: `"decoded_presentation_frames"` — frame 0 is the first playable decoded frame at the negotiated output sample rate after resampling (e.g., 24 kHz Holos, 44.1 kHz Supertonic, 48 kHz FlashSR, or Ogg Opus after stripping `OpusHead.pre_skip` and trimming trailing encoder padding at `final_granulepos`).
- `textUnits`: `"utf16_original"` (in capabilities and cached Reader sidecars) or `"utf16_prepared"` (in server-emitted live timing frames and offline sidecars for `reader-prepared-v1` requests, where Reader projects prepared spans back to exact original authored UTF-16 ranges).
  Offsets refer to the submitted strings, including leading and trailing whitespace skipped during synthesis. For a segmented Save block, join the original segments with one space before slicing by UTF-16 offsets.
- `wireFormat` (live descriptors only): `"framed-v1"` — opt-in proxy-safe framed live metadata stream on `POST /v1/synthesize`. Clients opt in by sending `"liveTimingVersion": 1` (unsupported versions return `400 {"error":"unsupported_live_timing_version"}`). Clients omitting `liveTimingVersion` continue receiving raw `audio/pcm` or `audio/ogg; codecs=opus`. When opted in, the response uses `Content-Type: application/vnd.holos.timed-audio.v1`, `X-Holos-Timing-Version: 1`, `X-Holos-Timing-Granularity: sentence|block`, and `X-Holos-Timing-Text-Units: utf16_prepared|utf16_original` alongside `X-Holos-Audio-Format` and `X-Holos-Sample-Rate`, carrying length-prefixed frames `[u8 type][u32be len][payload]`: `0x01` audio bytes (`pcm_s16le` or RFC 7845 `ogg_opus` pages), `0x02` real-time `TIMING_SPAN` JSON (`version`, `granularity`, `textUnits`, `sampleRate`, `utf16Start`, `utf16End`, `startFrame`, `endFrame`) emitted before or with its first matching audio chunk when exact span boundaries are known, and `0x03` terminal `TIMING_END` JSON (`speechFrames`, `breakFrames`, `totalFrames`, `spanCount`, plus `preSkip48k` and `opusOutputSampleRate: 48000` for Opus).
- `sidecar` (offline descriptors only): `"chapter.wav.timing.v1.json"` — optional versioned sidecar served alongside `chapter.wav` / `chapter.ogg`, `chapter.wav.idx`, and `chapter.wav.ready` (with `Content-Type: application/json`, `Content-Length`, and `X-Holos-Content-SHA256`), bound to `generation = sha256(recipe + ":" + requestSha256 + ":" + jobId)[0..39]`, `sampleRate`, `dataBytes`, and `blockCount`. Offline timing descriptors also advertise `maxSidecarBytes` (`2097152`, 2 MiB) and `maxSidecarJsonValues` (`190000`) to match Reader's download and structural JSON caps. When a chapter's full sentence-level timing exceeds either limit, the server preserves verified sentence spans for leading blocks within budget and downgrades remaining blocks to `"granularity": "block", "spans": []`. If only the timing file cannot be written, verified, or published, the chapter still becomes ready with its verified audio, index and ready marker. A 404 for the sidecar of a ready chapter means timing is unavailable; clients use block-level playback and highlighting. When timing is available, clients reject chapter-level mismatches or truncation and fall back to block-only highlighting for any block with `granularity: "block"` or invalid/non-monotonic spans.
- **Adaptive offline transition policy**: Adaptive Save Audio enforces a `135` ms intra-block transition pause between distinct voices when no explicit `breakMs >= 135` is supplied. Adaptive offline voice descriptors in `GET /v1/capabilities` include the `-vt135` policy tag in each voice's `recipe` (and `voiceTransitionPauseMs: 135` on the adaptive offline catalog) so Reader compatibility keys and fresh chapter generations distinguish post-transition saves from older pre-upgrade caches while unrelated catalog additions leave selected per-voice recipes unchanged.

## Opt-in structured narration controls (`narrationControls` v1)

`GET /v1/capabilities` advertises an additive `narrationControls` descriptor per operation (`live` and `offline`) and per voice across default, adaptive, FlashSR, and mixed voice catalogs:

- `version`: `1`
- `recipe`: `"narration-controls-v1"`
- `optIn`: `true`, `representation`: `"structured_json"`, `source`: `"explicit_authored"`, `distinctFromAutomaticEmotion`: `true`, `precedence`: `"explicit_over_automatic"`
- `supported`: engine-verified explicit controls for that voice and operation (currently `["rate", "breakMs"]`)
- `bounds`: `rate` (`0.5..2.0`, relative multiplier applied on top of user `speed` and clamped to `[0.5, 2.5]`) and `breakMs` (`0..2000` integer milliseconds of trailing silence emitted after speech at the active output sample rate)

Because controls are carried as a separate structured JSON object rather than inline markup, ordinary EPUB prose and literal text resembling XML/SSML or bracket markup are never parsed as markup, preserving `reader-prepared-v1` text identity and source UTF-16 offsets. Explicit authored controls take precedence over automatic emotion pacing on the segments where they are specified while keeping user `speed` overrides intact.

- **Live (`POST /v1/synthesize`)**: opt in by sending `"narrationControlsVersion": 1` and `"narrationControl": {"rate": ..., "breakMs": ...}` (at least one supported key). Replies include `X-Holos-Narration-Controls-Recipe` (e.g., `narration-controls-v1-r850-b300`).
- **Save Audio (`PUT /v1/jobs/{key}`)**: opt in by sending `"narrationControlsVersion": 1` (and optional `"narrationControlsRecipe": "narration-controls-v1"`) in `config`, and optional `"narrationControl"` on individual segments or blocks. Submit receipts and job status record `narrationControlsVersion`, `narrationControlsRecipe`, `narrationControlsPlanSha256`, and `narrationControlsSource`. Trailing `breakMs` is emitted immediately after each segment's speech so Live and Save Audio share exact frame alignment before the unchanged 260 ms trailing block pause.
- **Validation & compatibility**: unknown or voice-unavailable controls return `400 {"error":"unsupported_narration_control"}`; out-of-bounds or malformed controls return `400 {"error":"invalid_narration_control"}`; unsupported versions return `400 {"error":"unsupported_narration_controls_version"}`; a mismatched `config.narrationControlsRecipe` returns `412 {"error":"recipe_changed"}`. Clients omitting `narrationControlsVersion` receive unchanged headers, receipts, and audio.

## Opt-in read-only OPDS 1.2 catalog (`--opds-library-dir`)

When configured with `--opds-library-dir <path>` (or `HOLOS_OPDS_LIBRARY_DIR`), the gateway serves a read-only Atom OPDS 1.2 acquisition catalog for EPUB files inside that directory. When omitted, all `/v1/opds*` routes return `404` and `GET /v1/capabilities` omits `opds`.

- **Capability**: When enabled, `GET /v1/capabilities` includes `"opds": {"version": 1, "catalog": "/v1/opds/catalog.xml", "mediaType": "application/atom+xml;profile=opds-catalog;kind=acquisition", "readOnly": true}`. When `--opds-base-path <prefix>` (or `HOLOS_OPDS_BASE_PATH`) is configured to a non-root mount prefix (e.g., `/shelf` or `/shelf/`), `opds.catalog` becomes `"/shelf/v1/opds/catalog.xml"` and `"basePath": "/shelf"` is included.
- **Reverse-proxy subpath mount (`--opds-base-path` / `HOLOS_OPDS_BASE_PATH`)**:
  - Defaults to root (`""`). Accepts a validated URL path prefix starting with `/` (`<= 256` bytes, characters `[A-Za-z0-9._~/-]`, no `//`, `.`, `..`, query `?`, fragment `#`, or whitespace; trailing `/` normalized away; invalid values fail startup with `invalid_opds_base_path`).
  - All emitted OPDS Atom links (`self`, `start`, `previous`, `next`, `image`, `image/thumbnail`, `acquisition`) are prefixed with the configured base path while preserving `page`, `page_size`, `rev`, `edition`, `sha256`, and the 2 MiB feed budget.
  - Untrusted client/forwarded headers (`X-Forwarded-Prefix`, `X-Forwarded-Host`, `Forwarded`) are never trusted or used to rewrite OPDS links.
  - The gateway accepts OPDS requests on both `/v1/opds*` (strip-prefix proxy) and `<basePath>/v1/opds*` (pass-through-prefix proxy) with identical Bearer/Basic auth, book ID, revision, edition, and SHA-256 verification.
  - Example NGINX reverse-proxy config for mounting under `/shelf/`:
    ```nginx
    location /shelf/ {
        proxy_pass http://127.0.0.1:8787/; # strips /shelf/ before forwarding
        proxy_set_header Host $host;
    }
    ```
    (With `--opds-base-path /shelf/` set on `holos-reader-server`, or `proxy_pass http://127.0.0.1:8787;` for pass-through.)
- **Endpoints**:
  - `GET /v1/opds`, `GET /v1/opds/`, `GET /v1/opds/catalog.xml` (query params `page` 1-indexed, `page_size` `1..100`, default `20`): returns Atom OPDS 1.2 XML (`application/atom+xml;profile=opds-catalog;kind=acquisition;charset=utf-8`, bounded `<= 2,097,152` bytes per page by UTF-8-safely bounding display metadata while preserving full IDs, revision tokens, acquisition hashes, and cover links) with parsed OPF metadata (filename fallback), cover links when present, and EPUB acquisition links. Follow the feed's `next` and `previous` links to keep the same catalog revision; unpinned visits to an unchanged catalog state reuse the live revision token instead of displacing active snapshots, and `410 {"error":"opds_revision_expired"}` means the client must start again with a fresh feed. In-library file symlinks do not add duplicate rows; separate EPUBs with the same title remain distinct editions.
  - `GET /v1/opds/books/{id}/cover[?edition=<64-hex>]`: returns the EPUB's cover image (`image/jpeg`, `image/png`, `image/webp`, or `image/gif`). The catalog includes an opaque edition token in image and thumbnail links; a bound cover that is no longer available returns `410 {"error":"opds_edition_changed"}`. A bare cover URL still serves the current cover, or `404` if absent.
  - `GET /v1/opds/books/{id}/download[?sha256=<64-hex>]`: streams the raw EPUB (`application/epub+zip`) with `Content-Length`, `Content-Disposition`, and `X-Holos-Content-SHA256` bound to the opened file. The catalog normally advertises the EPUB's SHA-256 in the link. If an EPUB changes before a pinned page first obtains its digest, the feed keeps the original row and uses `?edition=<64-hex>` instead; that token is not a content digest. If the advertised edition is unavailable or has changed, either form returns `410 {"error":"opds_edition_changed"}` so the client can refresh the feed. A bare download URL still serves the current EPUB. The `sha256` and `edition` query parameters are mutually exclusive; malformed book queries return `400 {"error":"invalid_opds_query"}`.
- **Auth & bounds**: When a server token is configured, `/v1/opds*` accepts `Authorization: Bearer <token>` or HTTP `Authorization: Basic` where the password equals the server token (for OPDS 1.2 clients); non-OPDS routes remain strictly Bearer-only. Directory symlinks are not followed; symlinks escaping the library root and path-traversal attempts are rejected.

## Opt-in cross-device metadata sync (`--sync-state-dir`)

When configured with `--sync-state-dir <path>` (or `HOLOS_SYNC_STATE_DIR`) alongside an active bearer token, the gateway serves an opt-in metadata sync delta log for reading positions, bookmarks, and annotations (see [sync design](sync-design.md)). When omitted, `GET /v1/capabilities` omits `sync` and `/v1/sync/*` returns `422 {"error":"sync_unavailable"}`.

- **Capability**: When enabled, `GET /v1/capabilities` includes `"sync": {"version": 1, "endpoint": "/v1/sync", "ownerScope": "deployment-owner-v1", "fields": ["position", "bookmarks", "annotations"], "excludes": ["epub_bytes", "audio", "reading_stats"], "maxEventsPerBatch": 64, "maxRequestBytes": 262144}`. With an owners file, `ownerScope` is `multi-owner-v1`; authenticated status identifies the actual `ownerId`.
- **Endpoints** (Bearer token required):
  - `GET /v1/sync/status`: returns `{apiVersion, ownerId, latestSeq, generation, entityCounts}`.
  - `POST /v1/sync/events`: submits up to 64 mutation events (`eventId`, `entityType`, `syncId`, `bookSha256`, `editionGroupId`, `baseRevision`, `op`: `"upsert"|"delete"`, `clientUpdatedAtMs`, `payload`). Retrying a previously committed `eventId` returns `status: "duplicate"` without mutating state. Stale `baseRevision != currentRevision` returns `status: "conflict"` with authoritative `serverEntity` (no wall-clock auto-win).
  - `GET /v1/sync/events?since=<seq>&limit=<1..256>`: returns ordered committed events (`serverSeq > since`), including durable `op: "delete"` tombstones, with `latestSeq` and `hasMore`.
- **Storage, rotation & capacity**: `state.json` is the single durable commit point under `<sync_state_dir>/owners/<owner_id>/sync/` (`0700` dirs, `0600` files, `O_NOFOLLOW`, atomic `.pending` -> `.json` rename; `.generation` is maintained best-effort). When `state.json` approaches the 64 MiB active snapshot ceiling, the server automatically rotates older committed `events` and their `appliedEvents` receipts into immutable `0600` files under `<sync_state_dir>/owners/<owner_id>/sync/segments/seg-<firstSeq>-<lastSeq>.json`, keeping `GET /v1/sync/events?since=<seq>`, pull-anchor verification, tombstones, and `eventId` idempotent retries working seamlessly across restarts. If an owner genuinely exhausts active snapshot or per-owner sync capacity (`512` MiB), `POST /v1/sync/events` returns `507 {"error":"sync_storage_full"}` (distinct from transient `503` contention) while `GET /v1/sync/status` and `GET /v1/sync/events` remain available (`200`).

## Opt-in server dictionary and translation (`--dictionary-dir`)

When configured with `--dictionary-dir <path>` (or `HOLOS_DICTIONARY_DIR`) alongside an active bearer token or multi-owner auth, the gateway serves structured local dictionary lookup and translation from operator-provisioned `.hdict` packs. When omitted, `GET /v1/capabilities` omits `dictionary` and `/v1/dictionary/*` returns `404 {"error":"not_found"}`.

- **Capability**: When enabled, `GET /v1/capabilities` includes `"dictionary": {"version": 1, "endpoint": "/v1/dictionary/lookup", "modes": [...], "ownerScope": "...", "sourceId": "...", "sourceVersion": "sha256:...", "sources": [...], "languagePairs": [...], "externalTransfer": false, "maxTextCodePoints": 128, "maxContextCodePoints": 256, "maxResultEntries": 100, "maxResponseBytes": 131072, "privacyPolicy": "no_retention_local_only"}`. Per-source, per-pair, and top-level `modes` advertise `"translate"` only when at least one installed entry for that pack/direction provides a non-empty translation.
- **Endpoint** (`POST /v1/dictionary/lookup`, Bearer auth required):
  - Accepts JSON `{"text": "<word or phrase>", "source_lang": "de", "target_lang": "uk", "mode": "translate", "allow_external_transfer": false, "approved_context": "<optional bounded snippet>", "offset": 0, "limit": 100}` when the corresponding pack and mode are installed. Discover supported directions and modes from `dictionary.languagePairs` without sending any lookup text. `source_lang: "auto"` uses script detection, which cannot distinguish Latin-script languages such as English and German; send an explicit advertised source when the user chooses one.
  - Applies canonical Unicode NFC normalization to pack headwords and lookup queries (while echoing the submitted spelling in `query`), normalizes Ukrainian apostrophe variants (`'`, `’`, `ʼ`), strips combining acute stress marks (`\u0301`) for lemma resolution while prioritizing matching stressed homographs (`за́мок` vs `замо́к`) — including consulting compatible same-source bilingual fallbacks in same-language `lookup` mode when primary monolingual packs lack the requested stressed form — and resolves common Ukrainian/English inflections.
  - Returns `200` with structured `entries` (strictly bounded to at most `100` entries and `128 KiB` (`131072` bytes) serialized JSON per response, including the envelope and first entry at any `offset`), `status` (`"found"`, `"ambiguous"`, `"not_found"`), `mode`, `source_id`, `source_version`, `external_transfer: false`, `privacy_policy`, `context_used`, `translation`, `total_matches`, `returned_matches`, and `truncated` (forward-only: `true` when additional matches remain after the returned page, i.e. `returned_matches < total_matches - min(offset, total_matches)`, for both `"lookup"` and `"translate"`); `422 {"error":"unsupported_language_pair"}` when the requested language pair or translation direction is unavailable; or bounded `422 {"error":"dictionary_response_too_large","max_response_bytes":131072,...}` when even the first matching row at the requested `offset` exceeds the `128 KiB` serialized response cap (distinct from `200 {"status":"not_found"}`).
- **Privacy & independence**: Queried words and optional `approved_context` are never logged or retained on disk. Lookups run independently of live or offline narration jobs.

## Opt-in library search & annotation export (`--search-store`)

When configured with `--search-store <path>` alongside authentication, the gateway serves owner-scoped full-text book/annotation search and annotation export. Use `--disable-annotation-indexing` to exclude note and quote text from search without disabling book search or annotation export.

- **Sync integration (`--sync-state-dir`)**: Committed `annotation` entities in the owner's sync log (`POST /v1/sync/events`) are automatically reflected in that owner's annotation list, search, and export, without changing sync durability or owner isolation. When the edition has no indexed book metadata, `work:` and UTF-16-length-prefixed `work2:` identifiers provide fallback titles and authors without changing edition IDs. Truncated or malformed identifiers use valid UTF-8 display fallback.
- **Edition matching**: A synced annotation's edition SHA selects the indexed `editionId` in that owner's catalog, regardless of whether indexing or sync came first. If multiple books share that edition, the lexicographically first `bookId` wins. List, search, and export use its book ID and metadata without requiring another sync event. Direct annotations retain their supplied book IDs.
- **Book indexing (`PUT /v1/search/books/{bookId}`, `POST /v1/search/books/batch`)**: Each chapter `index` must be unique within its book, and each `blockId` unique within its chapter. Omitted values use the zero-based position in the corresponding array. Sparse integers from `0` to `2147483647` are valid. Duplicate or invalid coordinates (including collisions with implicit positions) or repeated book IDs in one batch reject the entire write with `400` and leave the index generation unchanged. For older stored collisions the first occurrence keeps its ID; later occurrences use the first free position at or after their array index, preserving all unique IDs.
- **Sync journal restore**: On restart, the search store verifies its saved sequence and event fingerprint against the owner's current sync history, including rotated history. If the history was rolled back or replaced, the annotation views are rebuilt from the surviving sync records and tombstones. A direct `PUT /v1/annotations/{id}` owns that row even if sync uses the same ID. The replacement view and checkpoint commit together; a failed publication returns `503` on annotation list, search, and export and can be retried without losing the prior projection. On the first upgrade from a sequence-only search store, rows matching current sync IDs can be recovered automatically. Old rows absent from that journal have no provenance and are retained rather than risking deletion of an operator annotation.
- **Search hits (`GET/POST /v1/search/query`)**: Each hit preserves source coordinates (`matchOffsetUtf16`, `matchLengthUtf16`) for jump-to-position and reports snippet-relative UTF-16 highlight coordinates (`snippetMatchOffsetUtf16`, `snippetMatchLengthUtf16`, `snippetMatchTruncated`). Long matched phrases keep the opening match visible inside the bounded snippet.
- **Annotation anchors & export (`GET/PUT/DELETE /v1/annotations*`, `GET/POST /v1/annotations/export`)**: Missing, empty, or unplaced (`chapterIndex < 0` or `blockId < 0`) locators and zero-evidence default coordinates are normalized to `anchorStatus: "unresolved"` (preserving original evidence) and excluded when `includeUnresolved=false`. In `POST /v1/annotations/export`, omitting `annotationIds` exports the full matching scope while supplying an explicit empty array `annotationIds: []` returns zero annotations across Markdown, JSON, plain text, and HTML.
- **Durability**: `books.json` and `annotations.json` are single atomic commit points (`0600` files, `O_NOFOLLOW`); `.generation` is maintained best-effort and authoritative generations are recovered on reopen. Storage failures return `503` separately from `400` malformed request errors.

### Supertonic & Combined Deployment Compatibility (S191)

Android Reader's "Test and save" check requires a **prepared primary voice** (`live.textModes` containing `reader-prepared-v1`). Standalone Supertonic 3 F1 is healthy for raw OpenAI/legacy requests but does **not** advertise a prepared primary voice, so pairing directly against standalone F1 is rejected without overwriting the saved endpoint.

| Deployment Profile | Descriptor Keys | `live.textModes` | Sample Rate | Advertised Timing | Opus Eligibility |
| --- | --- | --- | --- | --- | --- |
| Standalone Supertonic 3 F1 | `live` only (no prepared primary) | omitted / legacy only | 44,100 Hz | none / unverified | no |
| Combined Holos + prepared Supertonic (native) | `live`, `offline`, `preparedVoiceCatalog` | includes `reader-prepared-v1` | 44,100 Hz | sentence/word when emitted | eligible when supported |
| Combined Holos + negotiated mixed Supertonic | `live`, `offline`, `mixedVoiceCatalog` | includes `reader-prepared-v1` | 48,000 Hz | sentence/word when emitted | eligible (Opus profile) |

Before pairing, verify `live.textModes` contains `reader-prepared-v1` and confirm the selected preset appears in the relevant `preparedVoiceCatalog` or `mixedVoiceCatalog`. See `docs/operations.md` for combined deployment setup; do not relax client validation or fall back to raw book text.

### Optional Timing Sidecar 404 vs. Explicit Block Track (S193)

When a saved chapter's optional timing sidecar returns `404 Not Found`:

- The ready audio chapter supplies **no verified timing spans**.
- Block navigation remains available from the chapter's sample index.
- In Word highlighting mode, Reader may display local word-timeline **estimates** derived from the available word timeline (never claiming verified word alignment).

By contrast, when a valid sidecar returns an **explicit block-only track** or a **per-block downgraded invalid span**:

- The affected block receives **no estimated word highlight**.
- Valid neighboring sentence/word tracks in the same sidecar remain usable.
