# Container Packaging Verification (#23) and Windows Hosting Boundary (#33)

**Issues:** `HolosReaderServer #23` (Versioned Docker images) and `HolosReaderServer #33` (Windows WSL 2 vs native x86-64 hosting)  
**Base revision:** `8a048cadec13c616e686b4fabe21c6751a3d9002` (`dev`)

---

## 1. Local/Private Docker Verification (`#23`)

### Publication Policy & Release-Held Status

- **Public GHCR publication is explicitly RELEASE-HELD.** No public tags, releases, or registry pushes were performed during this verification.
- The local/private verification below qualifies both `Dockerfile` variants (`HOLOS_BUILD_ONNX_ADDONS=OFF` base and `HOLOS_BUILD_ONNX_ADDONS=ON` add-ons) on `linux/amd64` with pinned ONNX Runtime `1.32.0` (`sha256:99e1074c4b2197accd5073052a465361be17b89c093b8ffb6e6bd8f986c52df8`).
- Model weights, voice data, bearer tokens, and writable spool/state directories remain **strictly operator-provided** via read-only and private writable mounts (never baked into images).

### Verified Local Image Variants (`linux/amd64`)

| Role | Local Tag | Immutable Image Digest (`Id`) | Size | User | Bundled Notices |
| --- | --- | --- | ---: | --- | --- |
| Prior baseline (`f52691e`) | `holos-reader-server:w20-base-f52691e` | `sha256:f10efcf5358247de5bf20b35a6716a44aa8951ff46207c4a57816ac3afdc0d5d` | 264,350,439 B | `10001:10001` | `/usr/share/doc/holos-reader/*` |
| `dev` (`8a048ca`) Base (`OFF`) | `holos-reader-server:c18-dev-base-8a048ca` | `sha256:f7b90516808dc534a954ab86c1ffe3ac852b0419fc2b568169b16526087ee4dd` | 264,698,668 B | `10001:10001` | `LICENSE`, `LICENSE-HolosTTS.txt`, `LICENSE-ipa-uk.txt`, `THIRD_PARTY.md`, `onnxruntime/{LICENSE,ThirdPartyNotices.txt}` |
| `dev` (`8a048ca`) ONNX Add-ons (`ON`) | `holos-reader-server:c18-dev-onnx-8a048ca` | `sha256:0454fc2f2f5a512c9e471757ce73eef1f9df3d1e80c4eb4a62980c1cf3571753` | 267,549,329 B | `10001:10001` | Same + `holos-reader-server-local-emotion` binary |

### Upgrade, Rollback & `/healthz` Verification Results

Executed via [`native/tests/docker_local_verify.py`](../native/tests/docker_local_verify.py) with `--read-only`, `--tmpfs /tmp:rw,noexec,nosuid,size=64m`, loopback port publishing (`127.0.0.1:18787:8787`), read-only `/models` and `/run/holos-token`, and a shared persistent private volume mounted at `/data` (`TMPDIR=/data/spool`):

1. **Offline binary smoke (`--network none`):** `--help` exited `0` for `base` (`holos-reader-server`) and `onnx` (`holos-reader-server` and `holos-reader-server-local-emotion`).
2. **Prior container (`w20-base-f52691e`):** `/healthz` returned `200` (`{"backend":"ort-cpu","status":"ready"}`, ready in `2.819 s`). Unauthenticated `/v1/capabilities` returned `401`; authenticated returned `200`. Save Audio produced `chapter.wav` (`243,884 B`, SHA-256 `c9bd955812aa53edbf6cf5242446418e975d26a92438de785858768a153cb363`), `chapter.wav.idx` (`24 B`, `c125a488984a94688dc052c433c97636a2def9d2c26ae0dae8a82dedd7d3c483`), and `chapter.wav.ready` (`57 B`, `ac15f8f0f31e3cbd1c1a1151b1df7722273cab02a0a866c9b7c77f76d3a389f1`). Graceful `docker stop` left `0` spool directories.
3. **Upgrade (`c18-dev-base-8a048ca` on same persistent volume):** `/healthz` returned `200` (`1.606 s`). Prior persistent volume data verified untouched (`prior_cache_sha256_verified: true`). Save Audio matched prior container outputs **byte-for-byte** (`sha256_parity_with_prior: true`), and graceful stop left `0` spool directories.
4. **Rollback (`w20-base-f52691e` on same persistent volume):** `/healthz` returned `200` (`2.608 s`). Upgraded persistent volume data verified untouched (`upgrade_cache_sha256_verified: true`). Save Audio matched prior outputs **byte-for-byte** (`sha256_parity_with_prior: true`), and graceful stop left `0` spool directories.
5. **ONNX add-ons runtime (`c18-dev-onnx-8a048ca`):** `/healthz` returned `200` (`1.605 s`), `/v1/capabilities` returned `200`, graceful stop left `0` spool directories, and all test containers were removed.

### Versioned Release Publication Workflow (`#23`, Release-Held Until Owner Invocation)

- **Ordinary PR / `dev` CI (`.github/workflows/docker-image.yml`)** remains strictly **read-only local smoke only** (`permissions: contents: read`; zero registry logins or pushes).
- **Explicit release workflow (`.github/workflows/release-docker.yml`)** is triggered **only** by explicit owner `workflow_dispatch` (with `publish_dry_run` defaulting to `true` for preflight validation) or a strict semver tag push (`vMAJOR.MINOR.PATCH`).
- **Fail-closed provenance gate (`scripts/verify_server_release_provenance.sh`):**
  - Enforces strict semver (`MAJOR.MINOR.PATCH`) matching `project(HolosReaderServer VERSION ...)` in `native/CMakeLists.txt`.
  - Permits only `refs/heads/main` (for `workflow_dispatch`) or `refs/tags/v<version>` whose commit is an ancestor of `main`. Rejects `refs/heads/dev`, PR refs, invalid semver, and version mismatches fail-closed.
  - Enforces commit-to-tag binding: if `v<version>` already exists and points to a different commit SHA than `HEAD`, the workflow aborts.
- **Qualified variants (`linux/amd64` only):**
  - `base` (`HOLOS_BUILD_ONNX_ADDONS=OFF`): `ghcr.io/<owner>/holos-reader-server:v<version>-base`
  - `onnx` (`HOLOS_BUILD_ONNX_ADDONS=ON`): `ghcr.io/<owner>/holos-reader-server:v<version>-onnx`
  - Both images are stamped with OCI metadata labels (`org.opencontainers.image.version`, `org.opencontainers.image.revision`, `org.opencontainers.image.source`, `org.opencontainers.image.created`, `org.opencontainers.image.licenses`, `io.holosreader.variant`, `io.holosreader.onnx_addons`, `io.holosreader.ort_version`, `io.holosreader.ort_wheel_sha256`), scanned before push to confirm non-root `10001:10001`, bundled license notices, and zero baked model weights or private operator data, and attested with SBOM + build provenance when pushed.

#### Owner Release Invocation (When Authorized)

1. Ensure `native/CMakeLists.txt` `VERSION` is bumped on `main` and all CI checks are green.
2. Run a dry-run preflight first (builds, smoke-tests, and scans both `linux/amd64` variants with zero GHCR push):
   ```bash
   gh workflow run release-docker.yml --ref main -f publish_dry_run=true
   ```
3. When ready to publish versioned images to GHCR, either dispatch with `publish_dry_run=false` on `main` or push the matching `v<version>` tag on `main`:
   ```bash
   gh workflow run release-docker.yml --ref main -f publish_dry_run=false
   # or:
   git tag -a v0.2.0 -m "HolosReaderServer v0.2.0" && git push origin v0.2.0
   ```
4. Record the exact immutable `@sha256:...` digests printed in the workflow job summary for both `base` and `onnx` variants.

#### Operator Digest-Pinned Deployment, Upgrade & Rollback

Always pin deployments by immutable `@sha256:...` digest rather than mutable tags, keeping `/models` and `/run/holos-token` read-only and `/data` on a persistent private host volume (`chmod 0700`):

```bash
# 1. Pull by exact immutable digest from the release summary
IMAGE_V1="ghcr.io/<owner>/holos-reader-server@sha256:<old-digest>"
IMAGE_V2="ghcr.io/<owner>/holos-reader-server@sha256:<new-digest>"
docker pull "$IMAGE_V1"

# 2. Start container (read-only rootfs, loopback bind, operator-provided mounts)
docker run -d --name holos-reader-server \
  --read-only --tmpfs /tmp:rw,noexec,nosuid,size=64m \
  -p 127.0.0.1:8787:8787 \
  --user "$(id -u):$(id -g)" \
  --mount type=bind,src=/path/to/models,dst=/models,readonly \
  --mount type=bind,src=/path/to/holos-token,dst=/run/holos-token,readonly \
  --mount type=bind,src=/path/to/private-store,dst=/data \
  -e HOLOS_TOKEN_FILE=/run/holos-token \
  -e HOLOS_OFFLINE=1 \
  -e TMPDIR=/data/spool \
  "$IMAGE_V1"

# Verify health and authenticated capabilities
curl -fsS http://127.0.0.1:8787/healthz
curl -fsS -H "Authorization: Bearer $(cat /path/to/holos-token)" http://127.0.0.1:8787/v1/capabilities

# 3. Upgrade to new immutable digest (preserving mounted /data store)
docker pull "$IMAGE_V2"
docker stop -t 10 holos-reader-server && docker rm holos-reader-server
docker run -d --name holos-reader-server \
  --read-only --tmpfs /tmp:rw,noexec,nosuid,size=64m \
  -p 127.0.0.1:8787:8787 \
  --user "$(id -u):$(id -g)" \
  --mount type=bind,src=/path/to/models,dst=/models,readonly \
  --mount type=bind,src=/path/to/holos-token,dst=/run/holos-token,readonly \
  --mount type=bind,src=/path/to/private-store,dst=/data \
  -e HOLOS_TOKEN_FILE=/run/holos-token \
  -e HOLOS_OFFLINE=1 \
  -e TMPDIR=/data/spool \
  "$IMAGE_V2"
curl -fsS http://127.0.0.1:8787/healthz

# 4. Rollback to prior immutable digest (same /data store)
docker stop -t 10 holos-reader-server && docker rm holos-reader-server
docker run -d --name holos-reader-server \
  --read-only --tmpfs /tmp:rw,noexec,nosuid,size=64m \
  -p 127.0.0.1:8787:8787 \
  --user "$(id -u):$(id -g)" \
  --mount type=bind,src=/path/to/models,dst=/models,readonly \
  --mount type=bind,src=/path/to/holos-token,dst=/run/holos-token,readonly \
  --mount type=bind,src=/path/to/private-store,dst=/data \
  -e HOLOS_TOKEN_FILE=/run/holos-token \
  -e HOLOS_OFFLINE=1 \
  -e TMPDIR=/data/spool \
  "$IMAGE_V1"
curl -fsS http://127.0.0.1:8787/healthz
```

### Disposable Local Registry Digest Verification (`b4ecf23e`)

- Verified both `linux/amd64` variants (`v0.2.0-base` and `v0.2.0-onnx`) against a disposable local `registry:2` (`127.0.0.1:18850`, dedicated test port `18813`, zero public pushes):
  - `base` (`OFF`): `sha256:f16daad5e51001dba72ad672fdce2143619bbbb7cf4eebd100294c4e310bc2e4` (`266,018,743` B, `10001:10001`, zero model weights or private files).
  - `onnx` (`ON`): `sha256:618942f1b12881e7280590207db98a514dadefd23b032575394cccf1999452cf` (`270,090,416` B, `10001:10001`, zero model weights or private files).
- Removed local tags, pulled both variants strictly by `@sha256:...` digest, verified `/healthz` (`200`) and `/v1/capabilities` (`401` unauthenticated / `200` authenticated), upgraded `base -> onnx` and rolled back `onnx -> base` on the same mounted synthetic persistent store with exact SHA-256 parity (`chapter.wav` `ff95a98c5082b38f4bfe37568d7f52ed5ff5d883c180cfa090ecff00876dd0ea`, synthetic seed files untouched, `0` spool leftovers), and tore down all temporary containers and the disposable registry.
- **Public GHCR publication remains RELEASE-HELD** until explicitly authorized by the repository owner.

---

## 2. Windows Hosting Boundary (`#33`)

### Host Availability & Classification

- **Current status:** **Hardware / host-pending (`BLOCKED_NO_WINDOWS_WSL2_HOST`).**
- Checked host environment on HomePC (`Linux Home-PCL 7.3.5-arch1-1 x86_64`, EndeavourOS): no `wsl.exe` binary and non-WSL Linux kernel (`/proc/version` has no `Microsoft` / WSL signature). No authorized Windows 11 / WSL 2 test host is attached, so **zero Windows or WSL 2 runtime tests were fabricated or claimed**.

### Path 1: Windows via WSL 2 + Linux Container Image (Recommended Path Once Host Is Available)

Because the Linux `linux/amd64` container image (`#23`) already bundles the native binary and pinned ORT `1.32.0`, running it under WSL 2 (Docker Desktop or native Docker Engine inside WSL 2) avoids all Win32 portability gaps. When an authorized Windows/WSL 2 host is available, qualification must explicitly verify:

1. **Filesystem & mount boundary:** Store the writable spool (`TMPDIR`) and private state on the **WSL 2 Linux ext4 filesystem** (not `/mnt/c/...` DrvFS/9P) to preserve POSIX `rename(2)` atomicity, `0700`/`0600` mode enforcement, and `flock(2)` semantics. Model weights can be mounted read-only.
2. **Networking & trusted HTTPS:** Verify port forwarding / mirrored networking mode between Windows LAN interface, the HTTPS reverse proxy (NGINX/Caddy on Windows or inside WSL 2), and the container's loopback bind (`127.0.0.1:8787`), plus authentic Reader TLS certificate trust, capability discovery, Play, Save Audio, exact Retry, and restart recovery.
3. **Container restart behavior:** Verify WSL 2 shutdown (`wsl --shutdown`) / Docker restart preserves mounted private state and cleans up or safely isolates abandoned `holos-chapters-*` spool directories.

### Path 2: Native Windows x86-64 Build Evaluation (Separate Portability Track — Not Currently Supported)

Source audit of `native/CMakeLists.txt` and `native/src/` identifies concrete POSIX/Linux-only dependencies that currently prevent a native MSVC/MinGW Windows build without dedicated porting work:

| Subsystem | Current Linux/POSIX Implementation (`native/src/`) | Native Windows x86-64 Porting Requirement |
| --- | --- | --- |
| **Sockets & I/O multiplexing** | `<sys/socket.h>`, `<arpa/inet.h>`, `<netinet/tcp.h>`, `<poll.h>`, `<unistd.h>` (`gateway.cpp`, `main.cpp`) | Port to Winsock2 (`WSAStartup`, `WSAPoll`, `closesocket`, `SOCKET` handle vs `int` fd) |
| **Dynamic ORT loading** | `<dlfcn.h>` (`dlopen`/`dlsym` in `ort_cpu.cpp`) + Linux `.so` wheel in `native/tools/ort-cpu.lock` | Port to `LoadLibraryW`/`GetProcAddress` + pin Windows `onnxruntime.dll` (`win-x64`) SHA-256 & headers |
| **Spool & file locking** | `mkdtemp(3)`, `access(2)` (`jobs.hpp`), `flock(2)`, `open(2)`/`O_NOFOLLOW`, `chmod`/`fstat` (`voice_enrollment.cpp`) | Port to Win32 unique temp dirs, `LockFileEx`, Win32 ACLs / reparse-point checks, and handle open-file unlink differences (Windows cannot unlink/replace an open file while a reader holds a handle without `FILE_SHARE_DELETE`) |
| **Signals & threads** | `<pthread.h>` (`main.cpp`), POSIX `SIGINT`/`SIGTERM`/`SIGPIPE` handling | Port to `SetConsoleCtrlHandler` and `std::thread` / Win32 thread primitives |
| **Dependencies & CI** | `pkg-config` (`libcurl`, `opus`, `ogg`), system ICU, OpenSSL, ZLIB; `ubuntu-latest` CI only | vcpkg/MSYS2 dependency pinning + dedicated `windows-latest` GitHub Actions job |

**Boundary decision:** Keep **WSL 2 + Linux container** as the primary Windows target once a Windows host is available for qualification; treat **native Windows x86-64** as unsupported until the POSIX abstractions above and a dedicated `windows-latest` CI workflow are implemented and verified.
