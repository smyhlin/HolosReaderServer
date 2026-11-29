#!/usr/bin/env python3
"""Build a Triton repository from already-downloaded, hash-pinned HolosTTS ONNX files.

Provisioning may use Python; neither the gateway nor the inference container needs it.
"""

import argparse
import hashlib
import shutil
import tempfile
from pathlib import Path

REVISION = "5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f"
VERSION = 1
# Audited against get_inputs()/get_outputs() from the pinned ONNX graphs. The
# leading dimension 1 is part of the actual tensor, not a Triton batch axis.
MODELS = (
    (
        "holos_encoder", "encoder.onnx",
        "948e4ebcc0fac1c8a31f5804d65459275a841cffff78e75d11b4fb14ae183060",
        (("tokens", "INT64", (1, -1)), ("voice", "FP32", (1, 256)), ("speed", "FP32", (1,))),
        (("acoustic_tokens", "FP32", (1, 512, -1)), ("prosodic_tokens", "FP32", (1, -1, 512)),
         ("durations", "INT64", (1, -1))),
    ),
    (
        "holos_prosody", "prosody.onnx",
        "ac5ca06e46b4e4c44670ecb94744e4f5d4214931bfb070b1c63e9f50dbe5e901",
        (("prosodic_tokens", "FP32", (1, -1, 512)), ("frame_to_token", "INT64", (-1,)),
         ("voice", "FP32", (1, 256))),
        (("f0", "FP32", (1, -1)), ("energy", "FP32", (1, -1))),
    ),
    (
        "holos_source", "source.onnx",
        "ced5242be197382289663f8a0b2760c92593b7c8a4dfedb976e43b0420aeac6b",
        (("f0", "FP32", (1, -1)),), (("source", "FP32", (1, -1)),),
    ),
    (
        "holos_decoder_window", "decoder_window.onnx",
        "d75b9820a694a8bd6468aa6925817603f0853e2f906afd34cb3723772f65ee64",
        (("acoustic_tokens", "FP32", (1, 512, -1)), ("frame_to_token", "INT64", (-1,)),
         ("f0", "FP32", (1, -1)), ("energy", "FP32", (1, -1)), ("source", "FP32", (1, -1)),
         ("voice", "FP32", (1, 256))),
        (("audio", "FP32", (1, -1)),),
    ),
)


def config(name, inputs, outputs, device, gpu_id):
    lines = [
        f'name: "{name}"', 'backend: "onnxruntime"',
        'default_model_filename: "model.onnx"', "max_batch_size: 0",
        f"version_policy: {{ specific: {{ versions: [{VERSION}] }} }}",
    ]
    gpu = f" gpus: [{gpu_id}]" if device == "gpu" else ""
    lines += [f"instance_group: [{{ count: 1 kind: KIND_{device.upper()}{gpu} }}]"]
    for field, tensors in (("input", inputs), ("output", outputs)):
        entries = []
        for tensor, dtype, shape in tensors:
            dims = ", ".join(map(str, shape))
            entries.append(f'  {{ name: "{tensor}" data_type: TYPE_{dtype} dims: [{dims}] }}')
        # Deliberately no dynamic batching, decoupled mode, or TensorRT EP.
        lines.extend((f"{field}: [", ",\n".join(entries), "]"))
    return "\n".join(lines) + "\n"


def provision(onnx, target, device, gpu_id):
    if target.exists() or target.is_symlink():
        raise ValueError("target already exists")
    if not target.parent.is_dir():
        raise ValueError("target parent must be an existing directory")
    with tempfile.TemporaryDirectory(prefix=".holos-triton-", dir=target.parent) as tmp:
        root = Path(tmp) / "repository"
        root.mkdir()
        for name, filename, digest, inputs, outputs in MODELS:
            version = root / name / str(VERSION)
            version.mkdir(parents=True)
            # Verify the staged copy (not only the source) before publication.
            blob = version / "model.onnx"
            shutil.copyfile(onnx / filename, blob)
            with blob.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
                    raise ValueError(f"checksum mismatch for {filename}")
            (version.parent / "config.pbtxt").write_text(
                config(name, inputs, outputs, device, gpu_id), encoding="utf-8"
            )
        root.rename(target)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("onnx", type=Path, help="path to the pinned local onnx/ directory")
    parser.add_argument("repository", type=Path, help="new Triton model repository directory")
    parser.add_argument("--device", required=True, choices=("gpu", "cpu"))
    parser.add_argument("--gpu-id", type=int, help="GPU ordinal visible inside Triton; defaults to 0")
    args = parser.parse_args()
    if args.gpu_id is not None and (args.gpu_id < 0 or args.device != "gpu"):
        parser.error("--gpu-id requires --device gpu and a non-negative ordinal")
    try:
        provision(args.onnx, args.repository, args.device, args.gpu_id or 0)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(f"Prepared four HolosTTS stages from {REVISION}, version {VERSION}, on {args.device}.")


if __name__ == "__main__":
    main()
