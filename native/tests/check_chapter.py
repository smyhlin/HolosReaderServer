"""Verify exact little-endian samples, pause placement, index and v2 marker."""
import pathlib
import struct
import subprocess
import sys
import tempfile
import wave

with tempfile.TemporaryDirectory() as root:
    target = pathlib.Path(root) / "fixture"
    subprocess.run([sys.argv[1], target], check=True)
    assert (target / "chapter.wav.idx").read_bytes() == b"2\t0\t24000\n7\t30240\t12000\n"
    assert (target / "chapter.wav.ready").read_bytes() == (
        b"version=2\nsampleRate=24000\ndataBytes=96960\nblockCount=2\n")
    with wave.open(str(target / "chapter.wav")) as stream:
        assert stream.getparams()[:4] == (1, 2, 24000, 48480)
        assert stream.readframes(48480) == (
            struct.pack("<h", -259) * 24000 + bytes(12480)
            + struct.pack("<h", 516) * 12000 + bytes(12480))
