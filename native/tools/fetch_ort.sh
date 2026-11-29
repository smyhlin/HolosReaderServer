#!/bin/sh
set -eu
self=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
dest=${1:?usage: fetch_ort.sh DEST}
mkdir -p "$dest/include" "$dest/lib" "$dest/licenses"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
# v1.22.0 public API works with the backwards-compatible 1.32.0 library.
base=https://cdn.jsdelivr.net/gh/microsoft/onnxruntime@v1.22.0/include/onnxruntime/core/session
while read -r digest file; do
    test -n "$digest"
    curl --proto '=https' --tlsv1.2 -fsSL --retry 2 --max-time 60 "$base/$file" -o "$tmp/$file"
done < "$self/ort-headers.sha256"
(cd "$tmp"; sha256sum -c "$self/ort-headers.sha256")
cp "$tmp/"*.h "$dest/include/"
"${PYTHON:-python3.12}" -m pip --disable-pip-version-check download --no-deps --only-binary=:all: --require-hashes \
    -r "$self/ort-cpu.lock" -d "$tmp"
"${PYTHON:-python3.12}" - "$tmp" "$dest" <<'PY'
import hashlib, pathlib, zipfile, sys
source, target = map(pathlib.Path, sys.argv[1:])
with zipfile.ZipFile(next(source.glob("onnxruntime-*.whl"))) as wheels:
    with wheels.open("onnxruntime/capi/libonnxruntime.so.1.32.0") as f:
        binary = f.read()
    if hashlib.sha256(binary).hexdigest() != "6c1585d1bbf45b0712ea4a21b705c5fcb4ba04ff2e30f1fbf81a49faf658638f":
        raise SystemExit("ORT native binary checksum mismatch")
    (target / "lib/libonnxruntime.so").write_bytes(binary)
    for name in ("LICENSE", "ThirdPartyNotices.txt"):
        path = next(f for f in wheels.namelist() if f.startswith("onnxruntime/") and f.endswith("/" + name))
        (target / "licenses" / name).write_bytes(wheels.read(path))
PY
