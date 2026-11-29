#!/usr/bin/env python3
"""Stage checksummed Holos graphs and approved voice presets. Never called by the server."""
import argparse
import hashlib
from pathlib import Path
import shutil
import tempfile
import urllib.request
import zipfile

from provision_triton import REVISION, MODELS

SMALL = {
    "holos_onnx.json": (2566, "d83ca98a93515eef8bb85276bf5ae7710f07f6da39b87be3e6fedbfca4476919"),
    "voices.npz": (26289, "5124ef2311e03c89228cc62ffdf8cefd88f8c07f0d8161063a03538af8f1b436"),
}
SIZES = {"encoder.onnx": 266448569, "prosody.onnx": 68411510, "source.onnx": 2467810,
         "decoder_window.onnx": 209942803}
VOICE_DIGESTS = {
    84: "25921e295aa9d6b11e4fe04280e9ca2527e964137feb15b0799ccf0822246be7",
    43: "2bcc320b9268a02e991e765ab7d3d552384f6f6ce6894a64ba37a5293fc44a78",
}


def fetch(url, path, size):
    with urllib.request.urlopen(url, timeout=60) as source, path.open("xb") as output:
        left = size
        while chunk := source.read(min(left + 1, 1024**2)):
            left -= len(chunk)
            if left < 0:
                raise ValueError("oversized model asset")
            output.write(chunk)


def verified(path, size, checksum):
    if path.stat().st_size != size:
        raise ValueError("model asset size mismatch")
    with path.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != checksum:
            raise ValueError("model asset checksum mismatch")


def provision(target, upstream=None, adaptive=False):
    if target.exists() or target.is_symlink():
        raise ValueError("target must not already exist")
    if not target.parent.is_dir():
        raise ValueError("parent directory must already exist")
    with tempfile.TemporaryDirectory(prefix=".holos-model-stage-", dir=target.parent) as tmp:
        out = Path(tmp) / "onnx"
        out.mkdir()
        url = f"https://huggingface.co/patriotyk/HolosTTS/resolve/{REVISION}"
        for name, (size, digest) in {**SMALL, **{
            name: (SIZES[name], digest) for _, name, digest, _, _ in MODELS
        }}.items():
            if upstream:
                shutil.copyfile(upstream / name, out / name)
            else:
                fetch(f"{url}/onnx/{name}?download=true", out / name, size)
            verified(out / name, size, digest)
        # The pinned .npz has the expected C-order float32 .npy. read_array
        # (no pickle) after verifying the .npz digest; use local NumPy on the
        # provisioning workstation, not in the native server/container.
        from numpy.lib.format import read_array

        with zipfile.ZipFile(out / "voices.npz") as bundle:
            with bundle.open("names.npy") as names, bundle.open("values.npy") as values:
                ids = read_array(names, allow_pickle=False)
                voices = read_array(values, allow_pickle=False)
        if voices.shape != (len(ids), 256):
            raise ValueError("invalid voice bundle")
        for preset in (84, 43) if adaptive else (84,):
            matches = [i for i, name in enumerate(ids) if name == f"Speaker_{preset}"]
            if len(matches) != 1:
                raise ValueError("invalid voice bundle")
            embedding = out / f"speaker-{preset}.f32le"
            embedding.write_bytes(voices[matches[0]].astype("<f4").tobytes())
            verified(embedding, 1024, VOICE_DIGESTS[preset])
        (out / "voices.npz").unlink()
        if upstream:
            shutil.copyfile(Path(__file__).resolve().parents[1] / "LICENSE-HolosTTS.txt",
                            out / "HolosTTS-LICENSE")
        else:
            fetch(f"{url}/LICENSE", out / "HolosTTS-LICENSE", 32768)
        out.rename(target)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("target", type=Path)
    cli.add_argument("--from-local", type=Path,
                     help="offline source directory with the pinned upstream unmodified onnx files")
    cli.add_argument("--adaptive-voices", action="store_true", help="stage the pinned optional second preset")
    a = cli.parse_args()
    provision(a.target, a.from_local, a.adaptive_voices)
    print("Verified native HolosTTS ONNX streaming assets.")
