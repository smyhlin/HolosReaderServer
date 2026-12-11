"""Qualify an isolated real NVIDIA worker through the unchanged Reader HTTPS API."""
import argparse
from contextlib import closing
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import secrets
import select
import statistics
import subprocess
import tempfile
import time
from urllib.parse import urlsplit
from urllib.request import ProxyHandler, build_opener
import wave

from https_fixture import TrustedEndpoint

PHRASE = "Ранковий вітер ворушив листя старої липи, а над річкою підіймався туман."
TEXT_MODE = "reader-prepared-v1"


def local_worker(text):
    url = urlsplit(text)
    if (url.scheme != "http" or url.hostname != "127.0.0.1" or not url.port or
            url.username is not None or url.path or url.query or url.fragment):
        raise argparse.ArgumentTypeError("use an isolated worker at http://127.0.0.1:<port>")
    return text


def decoder_executions(worker, batch):
    name = "holos_decoder_batch" if batch > 1 else "holos_decoder_window"
    opener = build_opener(ProxyHandler({}))
    with opener.open(f"{worker}/v2/models/{name}/versions/1/stats", timeout=5) as response:
        model, = json.load(response)["model_stats"]
    return {entry["batch_size"]: int(entry["compute_infer"]["count"]) for entry in model["batch_stats"]}


def verify(args, worker=None, batch=1):
    backend = "ort-cpu" if worker is None else "triton-ort-cuda"
    if batch > 1:
        backend += "-batch"
    with tempfile.TemporaryDirectory(prefix="holos-cuda-contract-") as directory:
        token = secrets.token_hex(32)
        token_file = Path(directory, "token")
        token_file.touch(mode=0o600)
        token_file.write_text(token, encoding="ascii")
        env = {k: v for k, v in os.environ.items() if not k.startswith("HOLOS_")}
        env.update(HOLOS_OFFLINE="1", TMPDIR=directory)
        command = [args.server, "--assets", args.assets, "--ort-library", args.ort_library,
                   "--threads", "4", "--token-file", str(token_file), "--port", "0"]
        if worker:
            command += ["--backend", "triton-cuda", "--triton-url", worker,
                        "--triton-decoder-batch", str(batch)]
        proc = subprocess.Popen(command, env=env, stdout=subprocess.PIPE, text=True)
        try:
            assert select.select([proc.stdout], [], [], 90)[0], "gateway did not start"
            ready = proc.stdout.readline()
            assert ready.startswith(f"Holos Reader Server {backend} listening"), "gateway did not select requested backend"
            with closing(TrustedEndpoint(int(ready.strip().rsplit(":", 1)[-1]), identity="127.0.0.1")) as endpoint:
                return verify_api(endpoint, token, worker, batch, backend, args.iterations)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=30)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)


def verify_api(endpoint, token, worker, batch, backend, iterations):
    def request(method, path, body=None, auth=True):
        connection = http.client.HTTPSConnection("127.0.0.1", endpoint.port,
                                                 context=endpoint.client_context, timeout=90)
        headers = {"Content-Type": "application/json"}
        if auth:
            headers["Authorization"] = "Bearer " + token
        try:
            begin = time.monotonic_ns()
            connection.request(method, path, body, headers)
            response = connection.getresponse()
            first = response.read(2)
            first_ms = (time.monotonic_ns() - begin) / 1e6
            data = first + response.read()
            elapsed_ms = (time.monotonic_ns() - begin) / 1e6
            return response.status, response.headers, data, first_ms, elapsed_ms
        finally:
            connection.close()

    assert request("GET", "/v1/capabilities", auth=False)[0] == 401
    status, _, data, _, _ = request("GET", "/v1/capabilities")
    caps = json.loads(data)
    assert status == 200 and caps["apiVersion"] == 1
    for op in ("live", "offline"):
        assert caps[op]["backend"] == backend and caps[op]["sampleRate"] == 24000
    voice, recipe = (caps["live"][key] for key in ("voice", "recipe"))
    live_body = {"text": PHRASE, "voice": voice, "textMode": TEXT_MODE}

    def play():
        status, headers, pcm, first_ms, total_ms = request(
            "POST", "/v1/synthesize", json.dumps(live_body).encode())
        assert status == 200 and headers["X-Holos-Recipe"] == recipe
        assert headers["X-Holos-Sample-Rate"] == "24000" and headers["X-Holos-Audio-Format"] == "pcm_s16le"
        assert len(pcm) > 48000 and len(pcm) % 2 == 0 and any(pcm)
        return first_ms, total_ms, len(pcm) // 2

    play()  # Warm the gateway and inference worker before the matched observations.
    before_play = decoder_executions(worker, batch) if worker else {}
    live = [play() for _ in range(iterations)]
    after_play = decoder_executions(worker, batch) if worker else {}
    if worker:
        assert after_play[1] > before_play.get(1, 0)
        assert all(after_play.get(size, 0) == count for size, count in before_play.items() if size > 1)
        assert all(size == 1 or size in before_play for size in after_play)

    save_ms = []
    for _ in range(iterations):
        body = json.dumps({"config": {"recipe": caps["offline"]["recipe"], "textMode": TEXT_MODE, "speed": 1},
                           "chapters": [{"id": 3, "blocks": [{"id": 2, "text": PHRASE},
                                                            {"id": 7, "text": PHRASE}]}]}).encode()
        key = "/v1/jobs/" + secrets.token_hex(16)
        start = time.monotonic()
        status, _, receipt_data, _, _ = request("PUT", key, body)
        assert status == 202
        receipt = json.loads(receipt_data)
        assert receipt["id"] == key.rsplit("/", 1)[1]
        assert receipt["requestSha256"] == hashlib.sha256(body).hexdigest()
        assert request("PUT", key, body)[2] == receipt_data
        assert request("PUT", key, body + b" ")[0] == 409
        while True:
            status, _, data, _, _ = request("GET", key)
            state = json.loads(data)
            assert status == 200 and state["recipe"] == caps["offline"]["recipe"]
            if state["state"] == "ready":
                break
            assert state["state"] in ("queued", "rendering") and time.monotonic() - start < 90
            time.sleep(.01)
        save_ms.append((time.monotonic() - start) * 1000)
        assert state["completedBlocks"] == 2
        artifacts = {}
        for name in ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready"):
            status, headers, data, _, _ = request("GET", key + "/chapters/3/" + name)
            assert status == 200 and headers["X-Holos-Content-SHA256"] == hashlib.sha256(data).hexdigest()
            artifacts[name] = data
        rows = [tuple(map(int, line.split())) for line in artifacts["chapter.wav.idx"].splitlines()]
        assert [row[0] for row in rows] == [2, 7]
        with wave.open(io.BytesIO(artifacts["chapter.wav"]), "rb") as wav:
            assert wav.getparams()[:3] == (1, 2, 24000)
            offset, pause = 0, 24000 * 260 // 1000
            for _, start_frame, count in rows:
                assert start_frame == offset and count > 48000 and any(wav.readframes(count))
                assert wav.readframes(pause) == bytes(pause * 2)
                offset += count + pause
            assert wav.getnframes() == offset
        assert request("DELETE", key)[0] == 202
    after_save = decoder_executions(worker, batch) if worker else {}
    save_batches = {size: count - after_play.get(size, 0) for size, count in after_save.items()}
    if batch > 1:
        assert any(size > 1 and count > 0 for size, count in save_batches.items()), "Save issued no real batch"
    return {"backend": backend, "play_first_pcm_ms_median": round(statistics.median(row[0] for row in live), 2),
            "play_total_ms_median": round(statistics.median(row[1] for row in live), 2),
            "play_frames": sorted({row[2] for row in live}), "save_ready_ms_median": round(statistics.median(save_ms), 2),
            "save_frames": offset, "save_decoder_executions_by_batch_size": save_batches}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server")
    parser.add_argument("assets")
    parser.add_argument("ort_library")
    parser.add_argument("--singleton", type=local_worker)
    parser.add_argument("--batched", required=True, type=local_worker)
    parser.add_argument("--batch-size", type=int, choices=range(2, 9), default=4)
    parser.add_argument("--iterations", type=int, choices=range(1, 21), default=5)
    parser.add_argument("--compare-cpu", action="store_true")
    opts = parser.parse_args()
    results = []
    if opts.compare_cpu:
        results.append(verify(opts))
    if opts.singleton:
        results.append(verify(opts, opts.singleton))
    results.append(verify(opts, opts.batched, opts.batch_size))
    assert len({entry["save_frames"] for entry in results}) == 1
    assert all(entry["play_frames"] == results[0]["play_frames"] for entry in results)
    print(json.dumps(results, indent=2))
