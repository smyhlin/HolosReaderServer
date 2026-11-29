"""Development-only native C++ server HTTP smoke and first-PCM measurement."""
import argparse
import http.client
import json
import re
import selectors
import subprocess
import sys
import tempfile
import time
from contextlib import closing
from pathlib import Path

cli = argparse.ArgumentParser(description=__doc__)
cli.add_argument("binary", type=Path)
cli.add_argument("assets", type=Path)
cli.add_argument("--ort-library", type=Path)
cli.add_argument("--triton-url")
cli.add_argument("--stress", action="store_true")
cli.add_argument("--threads", type=int, default=4)
cli.add_argument("--runs", type=int, default=3)
a = cli.parse_args()
if not (a.ort_library or a.triton_url) or (a.ort_library and a.triton_url):
    cli.error("select exactly one inference runtime")
target = "ort-cpu" if a.ort_library else "triton-ort"
args = [str(a.binary.resolve()), "--assets", str(a.assets.resolve()), "--bind", "127.0.0.1",
        "--port", "0", "--threads", str(a.threads)]
args.extend(["--backend", "cpu", "--ort-library", str(a.ort_library.resolve())] if a.ort_library else
            ["--backend", "triton", "--triton-url", a.triton_url])
if a.stress:
    args.append("--stress")
body = json.dumps({"text": "Приві́т! Це переві́рка украї́нського озву́чення.\n\n"
                           "Насту́пний абза́ц чита́ється пі́сля пе́ршого.",
                   "voice": "holos-uk", "speed": 1.0}, ensure_ascii=False).encode()
with tempfile.TemporaryFile() as stderr:
    p = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=stderr)
    try:
        with selectors.DefaultSelector() as selector:
            selector.register(p.stdout, selectors.EVENT_READ)
            if not selector.select(100):
                raise RuntimeError("startup timed out")
            line = p.stdout.readline().decode()
        port_match = re.search(r"127\.0\.0\.1:(\d+)\s*$", line)
        if not port_match:
            stderr.seek(0)
            raise RuntimeError(f"startup failed: {stderr.read(1000).decode(errors='replace')}")
        port = int(port_match[1])
        with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=30)) as conn:
            conn.request("GET", "/healthz")
            rr = conn.getresponse()
            assert rr.status == 200 and json.loads(rr.read()) == {"status": "ready", "backend": target}
        with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=30)) as conn:
            conn.request("GET", "/v1/voices")
            rr = conn.getresponse()
            assert rr.status == 200 and json.loads(rr.read())["voices"][0]["id"] == "holos-uk"
        measurements = []
        for _ in range(a.runs):
            with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=30)) as conn:
                start = time.perf_counter()
                conn.request("POST", "/v1/synthesize", body, {"Content-Type": "application/json"})
                rr = conn.getresponse()
                assert rr.status == 200, (rr.status, rr.read())
                assert rr.getheader("Transfer-Encoding") == "chunked"
                assert rr.getheader("X-Holos-Audio-Format") == "pcm_s16le"
                assert rr.getheader("X-Holos-Sample-Rate") == "24000"
                first = rr.read(256)
                first_ms = (time.perf_counter() - start) * 1000
                rest = rr.read()  # requires the terminating chunk
                finish_ms = (time.perf_counter() - start) * 1000
                assert len(first) == 256 and len(rest) > 48000 and len(rest) % 2 == 0 and any(rest)
                measurements.append({"first_pcm_ms": round(first_ms, 1), "completion_ms": round(finish_ms, 1),
                                     "pcm_bytes": len(first) + len(rest)})
        print(json.dumps({"backend": target, "sample_rate": 24000, "runs": measurements}))
    finally:
        p.terminate()
        try:
            p.wait(10)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
            raise
sys.exit(0)
