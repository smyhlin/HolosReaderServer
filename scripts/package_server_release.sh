#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

fail() { printf 'PACKAGE_ERROR: %s\n' "$*" >&2; exit 1; }
[[ $# == 4 ]] || fail 'usage: package_server_release.sh <local-image> <version-without-v> <base|onnx> <output-dir>'
image=$1 version=$2 variant=$3 output=$4
[[ $version =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]] || fail 'expected version MAJOR.MINOR.PATCH'
case $variant in
  base) addons=OFF ;;
  onnx) addons=ON ;;
  *) fail 'expected base or onnx variant' ;;
esac

# Resolve the tag once so extraction and verification cannot use different images.
metadata=$(docker image inspect --format '{{.Id}}|{{.Os}}/{{.Architecture}}|{{index .Config.Labels "org.opencontainers.image.version"}}|{{index .Config.Labels "org.opencontainers.image.revision"}}|{{index .Config.Labels "io.holosreader.onnx_addons"}}' -- "$image")
IFS='|' read -r image_id platform image_version revision image_addons <<< "$metadata"
[[ $image_id =~ ^sha256:[0-9a-f]{64}$ && $platform == linux/amd64 ]] || fail 'expected a local linux/amd64 image'
[[ $image_version == "$version" && $revision =~ ^[0-9a-f]{40}$ ]] || fail 'missing or mismatched OCI version/revision labels'
[[ $image_addons == "$addons" ]] || fail 'image add-on label does not match the requested variant'

work=$(mktemp -d)
container= archive_tmp=
cleanup() {
  if [[ -n $container ]]; then docker rm -v "$container" >/dev/null; fi
  if [[ -n $archive_tmp ]]; then rm -f -- "$archive_tmp"; fi
  rm -rf -- "$work"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
container=$(docker create --network none "$image_id")
mkdir -p "$work/bin" "$work/lib" "$work/licenses/onnxruntime" "$work/licenses/vendor"
copy() { docker cp "$container:$1" "$work/$2"; }

executables=(holos-reader-server)
if [[ $variant == onnx ]]; then executables+=(holos-reader-server-local-emotion); fi
for binary in "${executables[@]}"; do
  copy "/usr/local/bin/$binary" "bin/$binary"
done
copy /opt/onnxruntime/lib/libonnxruntime.so lib/libonnxruntime.so
notices=/usr/share/doc/holos-reader
for notice in LICENSE LICENSE-HolosTTS.txt LICENSE-ipa-uk.txt THIRD_PARTY.md \
    onnxruntime/LICENSE onnxruntime/ThirdPartyNotices.txt \
    vendor/SOURCES.md vendor/picohttpparser.LICENSE vendor/nlohmann-json.LICENSE; do
  copy "$notices/$notice" "licenses/$notice"
  [[ -f $work/licenses/$notice && ! -L $work/licenses/$notice && -s $work/licenses/$notice ]] || fail "invalid or missing notice: $notice"
done
copy "$notices/onnxruntime/ort-cpu.lock" ort-cpu.lock
read -r ort_package ort_hash < <(grep '^onnxruntime==' "$work/ort-cpu.lock")
ort_version=${ort_package#onnxruntime==}
ort_sha256=${ort_hash#--hash=sha256:}
[[ $ort_version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ && $ort_sha256 =~ ^[0-9a-f]{64}$ ]] || fail 'invalid bundled ORT lock'
rm -- "$work/ort-cpu.lock"

# ELF headers are checked on the host; dynamic dependency resolution uses Debian 13.
for elf in "$work"/bin/* "$work/lib/libonnxruntime.so"; do
  [[ -f $elf && ! -L $elf ]] || fail "invalid executable or library: $elf"
  header=$(readelf -h -- "$elf")
  grep -Eq 'Class:[[:space:]]+ELF64$' <<< "$header" &&
    grep -Eq 'Machine:[[:space:]]+Advanced Micro Devices X86-64$' <<< "$header" || fail "expected ELF64 x86-64: $elf"
done
docker run --rm --network none --read-only --entrypoint /bin/sh "$image_id" -eu -c '
  test "$(. /etc/os-release; echo "$ID:$VERSION_ID")" = debian:13
  addons=$1
  shift
  for binary do
    help=$("/usr/local/bin/$binary" --help)
    case "$addons:$help" in
      ON:*--contextual-stress-manifest*|OFF:*) ;;
      *) echo "Missing Contextual Stress flag in $binary" >&2; exit 1 ;;
    esac
    case "$addons:$help" in
      OFF:*--contextual-stress-manifest*) echo "Unexpected Contextual Stress flag in $binary" >&2; exit 1 ;;
    esac
    case "$binary:$help" in
      holos-reader-server-local-emotion:*--local-emotion-manifest*|holos-reader-server:*) ;;
      *) echo "Missing local Emotion Pacing flag in $binary" >&2; exit 1 ;;
    esac
    deps=$(ldd "/usr/local/bin/$binary")
    case "$deps" in *"not found"*) printf "%s\n" "$deps" >&2; exit 1 ;; esac
  done
  test "$addons" = ON || test ! -e /usr/local/bin/holos-reader-server-local-emotion
  deps=$(ldd /opt/onnxruntime/lib/libonnxruntime.so)
  case "$deps" in *"not found"*) printf "%s\n" "$deps" >&2; exit 1 ;; esac
' sh "$addons" "${executables[@]}"

cat > "$work/README.md" <<'EOF'
# HolosReaderServer native release

This archive targets Debian 13 (Linux x86-64), CPU only. It bundles ONNX Runtime
but uses the system C/C++ and other shared libraries. On Debian 13 install:

```sh
sudo apt install ca-certificates libcurl4t64 libicu76 libssl3t64 libstdc++6 libopus0 libogg0 zlib1g
```

From the directory where you extracted the archive, run:

```sh
./bin/holos-reader-server --assets /absolute/path/to/models/onnx \
  --ort-library "$PWD/lib/libonnxruntime.so"
```

Replace the assets path with your separately provisioned model bundle. The default
listener is loopback. See the [operator guide](https://github.com/smyhlin/HolosReaderServer/blob/main/docs/operations.md)
for supported models, authentication, HTTPS, and writable spool/state paths.

The `onnx` variant includes the optional Contextual Stress code and a separate
`holos-reader-server-local-emotion` executable. Both add-ons require separate
operator-provided manifests and assets. Neither variant ships weights, voice
files, configuration, credentials, or user data. See `licenses/` for the notices.
EOF
printf '%s\n' "version=$version" "revision=$revision" "variant=$variant" \
  "platform=$platform" 'distribution=debian:13' "onnx_addons=$addons" \
  "onnxruntime_version=$ort_version" "onnxruntime_wheel_sha256=$ort_sha256" \
  "source_image_id=$image_id" > "$work/BUILD-METADATA.txt"

mkdir -p -- "$output"
archive="HolosReaderServer-v${version}-linux-amd64-${variant}.tar.gz"
archive_tmp=$(mktemp -- "$output/.$archive.XXXXXX")
tar --sort=name --format=gnu --mtime=@0 --owner=0 --group=0 --numeric-owner \
  --mode='u+rw,go+rX,go-w' -C "$work" -cf - BUILD-METADATA.txt README.md bin lib licenses |
  gzip -n > "$archive_tmp"
chmod 0644 "$archive_tmp"
mv -fT -- "$archive_tmp" "$output/$archive"
archive_tmp=
printf '%s\n' "$output/$archive"
