# Docker deployment and Windows limits

The release container target is **Linux amd64 (x86-64), CPU**. `base` includes the standard gateway, and `onnx` adds Contextual Stress support and the separate `holos-reader-server-local-emotion` binary. Both ship CPU ONNX Runtime and notices, not model graphs, voice data, library files, credentials or writable state.

## Run on Linux

Use Docker Engine 28.0 or later with the default NAT bridge for [loopback-only publishing](https://docs.docker.com/engine/network/port-publishing/#publishing-ports). Stage [HolosTTS](../README.md#stage-one-model) or [Supertonic 3](operations.md#stage-supertonic-3) before running the image. In the same shell, choose one image source:

- **Published image:** If an image has been published, obtain the full GHCR `repository@sha256:…` reference for your variant from the [release](https://github.com/smyhlin/HolosReaderServer/releases) or corresponding [release workflow summary](https://github.com/smyhlin/HolosReaderServer/actions/workflows/release-docker.yml). Enter that reference below, not a version tag or local image ID.

  ```sh
  printf 'Published image reference: '
  IFS= read -r image
  docker pull --platform linux/amd64 "$image"
  ```

- **Local image:** From the matching source checkout, build a local image. Use `ON` instead of `OFF` for `onnx`. Keep a separate tag per build if you intend to compare versions.

  ```sh
  image=holos-reader-server:local-base
  docker build --platform linux/amd64 --build-arg HOLOS_BUILD_ONNX_ADDONS=OFF -t "$image" .
  ```

Run as a non-root host user who can use Docker. This example maps the Linux host user's UID/GID so it can read the private credential file and write the spool. The image defaults to `10001:10001`; if using that default or a user namespace, provision compatible mount ownership for the actual container user. Don't make a secret world-readable to resolve a mount problem.

```sh
data="$HOME/.local/share/holos"
install -d -m 0700 "$data/auth" "$data/spool"
# First setup only; skip if the token was already generated.
(umask 077; set -C; openssl rand -hex 32 > "$data/auth/server-token")

start_holos() {
  docker run -d --name holos-reader-server --restart unless-stopped \
    --platform linux/amd64 --read-only --tmpfs /tmp:rw,noexec,nosuid,size=64m \
    --cap-drop ALL --security-opt no-new-privileges \
    --user "$(id -u):$(id -g)" -p 127.0.0.1:8787:8787 \
    --mount "type=bind,src=$data/models/onnx,dst=/models,readonly" \
    --mount "type=bind,src=$data/auth,dst=/run/holos-auth,readonly" \
    --mount "type=bind,src=$data/spool,dst=/spool" \
    -e HOLOS_TOKEN_FILE=/run/holos-auth/server-token \
    -e HOLOS_OFFLINE=1 -e TMPDIR=/spool \
    "$1"
}

start_holos "$image"
```

The listener binds to IPv4 inside the container; Docker exposes it on **host loopback only**. Do not publish the port on every host interface or attach untrusted containers to a network that can reach the gateway. Put the [trusted HTTPS proxy](reader-api-v1.md#self-hosted-https) on the host and send it to `127.0.0.1:8787`. This bridge configuration isn't the private-LAN HTTP setup.

After warmup, run the [health, authenticated capabilities and sample checks](../README.md#start-and-check-the-native-server), then [try Save Audio](operations.md#try-save-audio-on-loopback). `docker logs holos-reader-server` shows startup failures. If it restarts repeatedly, stop it and check the mount sources, UID/GID, selected bundle, host port and available memory. A running container or healthy live gateway does not guarantee the spool is writable or the optional profiles loaded.

### Add models, state, or local profiles

- **Standalone Supertonic:** Change the source mounted at `/models` to your [Supertonic 3 bundle](operations.md#stage-supertonic-3) and add `-e HOLOS_MODEL=supertonic-3 -e HOLOS_SUPERTONIC_VOICE=F1`, using the staged preset.
- **Mixed Holos + Supertonic:** Stage [adaptive Holos voices](operations.md#optional-narration-profiles) in `$data/models/holos-adaptive` and [Supertonic 3 with all ten styles](operations.md#stage-supertonic-3) in `$data/models/supertonic-3`. In `start_holos`, **replace** the `/models` mount with these lines. Keep the token, spool and `HOLOS_OFFLINE=1` from the base command.

  ```sh
    --mount "type=bind,src=$data/models/holos-adaptive,dst=/models,readonly" \
    --mount "type=bind,src=$data/models/supertonic-3,dst=/supertonic,readonly" \
    -e HOLOS_MODEL=holos -e HOLOS_ADAPTIVE_VOICES=1 \
    -e HOLOS_SUPERTONIC_ASSETS=/supertonic \
  ```

  Check authenticated `GET /v1/capabilities` with `X-Holos-Voice-Catalog: mixed-pcm-v1`. Both live and offline catalogs should offer Holos and Supertonic on the mixed 48 kHz timeline. Refresh Reader’s connection before assigning roles.
- **Owners file:** Mount the containing directory as shown above. Use `-e HOLOS_OWNERS_FILE=/run/holos-auth/owners.json` **instead** of `HOLOS_TOKEN_FILE`. Atomic replacement is visible inside a directory mount.
- **OPDS and dictionaries:** Add separate read-only bind mounts and set `HOLOS_OPDS_LIBRARY_DIR` and/or `HOLOS_DICTIONARY_DIR` to the corresponding container paths.
- **Private durable state:** Create distinct private writable bind mounts for enabled sync, search and voice stores. Set `HOLOS_SYNC_STATE_DIR`, `HOLOS_SEARCH_STORE` and/or `HOLOS_PRIVATE_VOICE_STORE` to those container paths. Do not use `/spool`, `/tmp`, or the image filesystem for durable state. Follow the [backup and restore procedure](operations.md#storage-backups-and-upgrades).
- **Loopback-only profiles:** Contextual Stress, Dynamic Emotions and private voice enrollment require the gateway itself to bind to `127.0.0.1` or `::1`; publishing a Docker bridge port on *host* loopback does not satisfy that requirement. On Linux Docker Engine with host networking, replace `-p 127.0.0.1:8787:8787` with `--network host -e HOLOS_BIND=127.0.0.1`, leaving the TLS proxy on the host. For separate namespaces, see the [private relay layout](contextual-stress-profile.md). Mount all model assets read-only; use container paths for manifests and their contents. For Dynamic Emotions, select the `onnx` image and add `--entrypoint /usr/local/bin/holos-reader-server-local-emotion` before the image argument. See [profile requirements](operations.md#optional-narration-profiles) before enabling any add-on.

## Upgrade or roll back

1. Record the old digest (or keep the local image by ID), start command, mounts and model pins. Obtain the new digest and pull it without changing the running container. Save the current `image` as `old_image` before selecting a new one. For a local build, capture the exact current image ID with `docker inspect --format '{{.Image}}' holos-reader-server` and keep that image.
2. Download any needed completed chapters, quiesce clients, and stop with `docker stop -t 120 holos-reader-server`. Back up optional persistent stores and configuration while stopped. Follow [operations](operations.md#storage-backups-and-upgrades); the spool cannot recover jobs after a restart.
3. Remove only the stopped container with `docker rm holos-reader-server`, then run `start_holos "$image"` with the new pinned image and the same mount layout. Verify local health, authenticated capabilities and a synthetic Play/Save operation through HTTPS before reopening access.
4. If rollback is needed, stop the candidate, retain a copy of its state, and restore the matching pre-upgrade snapshot if backwards compatibility is unknown. Remove the stopped candidate and use `start_holos "$old_image"` with the prior config and assets. Repeat the same checks. Never use two running containers with the same writable stores.

### Reference evidence

The [local Docker fixture](../native/tests/docker_local_verify.py) recorded upgrade/rollback on Linux amd64 at `8a048cadec13c616e686b4fabe21c6751a3d9002`: both variants booted; the base upgrade/rollback preserved synthetic mounted data, reproduced all three Save Audio artifacts byte-for-byte and left no spool directories after graceful stop. A later disposable-registry run at `b4ecf23e` exercised digest-only pulls and base/onnx replacement against the same synthetic store. These are local test snapshots, not GHCR references or Windows/device qualification.

## Windows and other platforms

There is **no native Windows binary**. The code uses POSIX sockets, `dlopen`, signals, filesystem permissions and advisory locking. The release does not qualify Windows, WSL 2, ARM64 or emulation. Intel Arc and AMD Radeon GPU paths are not qualified for this release; [NVIDIA Triton](triton-native.md) is a separate deployment, not bundled GPU execution.

If evaluating Windows yourself, use an x86-64 Windows machine with WSL 2 and a Linux Docker Engine or Docker Desktop in Linux-container mode. Run the Linux commands from the WSL distribution. Keep private state, credentials and spool on its Linux filesystem, not `/mnt/c`, so POSIX modes, locks and atomic rename can be verified. Qualify the Windows-to-WSL ingress and certificate trust on the exact Reader client; do not assume localhost forwarding or mirrored networking gives the desired LAN access. Check authenticated capabilities, Play, Save and the [restart/restore boundary](operations.md#storage-backups-and-upgrades) before relying on that host.
