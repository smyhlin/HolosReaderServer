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
    0: "c2fbf3cc3fb74f3b3fd436f8a5baa7d108aa460d4e135e6595a447624c55e84c",
    1: "495db2eb8c10ecc599978843d5d9fadcb3559017fc4b03f279dc1a0801df415f",
    3: "61c9fd385f46b3d0f92b5ed57726e30b6d68c02f86a16d9bca5d413716543fd3",
    11: "3d786c1d02001e598dcafde2ba228a5441f570cf10139f4635458cc46e1b8396",
    12: "cfbadbc81a6b79c3825d01be3d38662ed09c5f159959df4165bf1d3f30c41bb6",
    16: "4736d1f327b62c5f974c2748473a1f175518762de5402193c73226742354f8c1",
    17: "1bedb794a790fdd8daab482f656f43a39f77c628799fa3503a9b1d0bcab95b5c",
    18: "4436ad5ba8874792ea6ce180b07a3771ba3280c3984a90c4a66cc8311b36787b",
    21: "06331fdccb1e4f65690bf8d87b85de3eb93def0c6694e6c09f3250e4e740fc7f",
    24: "c1294222a0258dbb806a5d00961977a2ff0c383413ce3e71f99bec2d8d926db6",
    26: "0890b99141521029fd7626d94eb4ec03980d19ad901441dc8b0f4c9b148ca76d",
    29: "56038ca8858fbcd6514733ac0d1477e8dc2f2a6e9f67e424782d418303fa5bab",
    30: "1d8ef71c7b711776616cbbb46abac52b3b29e9ac95467658e3ddf292f774988d",
    34: "8fe421a4c30f2280dcacc5d9f4842f2e7f81b50cc6078e6749a4119133f1bfed",
    35: "bf4c3f5a7832842268007778b58c89dd9df6236627335906f0900f418e3048c3",
    36: "1cd9a18f8071b8882e7e1318ce47232dfc7c0392d2d1efedd7f3d87d5d623470",
    37: "95c4e0f367c0d27f9b606f3142f535fe9321c03084f9d4ba1910cc58f9c77c42",
    42: "834edcf75f688b94db01c3cc66dd0188802c2bdc8e6f1a2f304c087c0949b14c",
    43: "2bcc320b9268a02e991e765ab7d3d552384f6f6ce6894a64ba37a5293fc44a78",
    53: "88ffc0ca7a0c9baa301d3f89753fe4c9af038b22c65ab2f7ee96cea3eb7d9786",
    56: "d552b46e5efb56090c15b533023f48604b72ab718425c1911c48c82ebe794488",
    59: "ad0d957e3633c6ee4f2ede858f69ce77709fbcac027eda32a04ba3c23c5323c5",
    67: "661948f7e5a77a85ca430c1fa11a8e73cc812a7f0dec5037ecb8ae7d5a523636",
    69: "c74ae41908beec06d306912772b03316f657844293561af9ebfb4df96bd7e492",
    78: "23281aab6efdfbf42ad36431de0176c768607e0cc582bab40bc68134905f8914",
    84: "25921e295aa9d6b11e4fe04280e9ca2527e964137feb15b0799ccf0822246be7",
    100: "2fb9a7165c37d5fa8d9de15a4151669dbf4726af479edcde4622bce0cd26a79a",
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


def provision(target, upstream=None, adaptive=False, all_voices=False):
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
        for preset in VOICE_DIGESTS if all_voices else (84, 43) if adaptive else (84,):
            upstream_name = "Гаська Шиян" if preset == 100 else f"Speaker_{preset}"
            matches = [i for i, name in enumerate(ids) if name == upstream_name]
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
    cli.add_argument("--all-voices", action="store_true", help="stage all presets from the pinned voice bundle")
    a = cli.parse_args()
    provision(a.target, a.from_local, a.adaptive_voices, a.all_voices)
    print("Verified native HolosTTS ONNX streaming assets.")
