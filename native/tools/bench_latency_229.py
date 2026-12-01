#!/usr/bin/env python3
"""
Replayable JSONL latency benchmark harness for HolosReader #229 and HolosReaderServer.

Separates clock domains cleanly:
- host_server_monotonic_ms: std::chrono::steady_clock from GET /v1/diagnostics/timings
  (queue_wait_ms, first_server_pcm_ms, server_synthesis_ms, server_total_ms)
- host_client_monotonic_ms: time.monotonic() on host HTTPS benchmark client
  (first_complete_client_frame_ms, last_frame_ms)
- guest_avd_monotonic_ms: SystemClock.elapsedRealtimeNanos() on Android AVD via HolosTtsDiag / HolosPerf
  (first_complete_client_frame_ms [first_write], first_buffer_ms, ttfp_ms, first_positive_head_ms, last_frame_ms)
  Always labeled as route="avd_host_loopback_https" (QEMU 10.0.2.2 -> host), never as mobile OTA.

Sanitization: never writes book text, bearer tokens, or private endpoints to JSONL or stdout.
"""

import argparse
import concurrent.futures
import hashlib
import http.client
import http.server
import json
import os
import re
import secrets
import socket
import ssl
import statistics
import subprocess
import sys
import threading
import time
from contextlib import ExitStack, closing
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

# Pinned synthetic Ukrainian passage: Holos 220 Calibrated QA, Ch1 P1 & P2 (431 chars)
PASSAGE_P1 = (
    "Розділ 1, абзац 1. Іван відповів спокійним голосом, що світло в кімнаті "
    "залишиться увімкненим аж до раннього світанку. Стіни старої бібліотеки "
    "зберігали тишу, поки вітер обережно торкався засклених віконниць надворі."
)
PASSAGE_P2 = (
    "Розділ 1, абзац 2. Стіни старої бібліотеки зберігали тишу, поки вітер "
    "обережно торкався засклених віконниць надворі. За вікном тихо падав "
    "вечірній сніг, а на дерев'яному столі рівно світилася тепла настільна лампа."
)
PASSAGE_TEXT = f"{PASSAGE_P1} {PASSAGE_P2}"
PASSAGE_SHA256 = hashlib.sha256(PASSAGE_TEXT.encode("utf-8")).hexdigest()[:16]

# Alternating Latin-square order across 3 pairs so every backend appears in 1st, 2nd, and 3rd position
DEFAULT_PAIR_ORDERS = [
    ["cpu", "cuda-singleton", "cuda-batch2"],
    ["cuda-batch2", "cpu", "cuda-singleton"],
    ["cuda-singleton", "cuda-batch2", "cpu"],
]


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def stop_proc(proc: subprocess.Popen) -> None:
    if proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def make_streaming_proxy(backend_port: int):
    class StreamingProxyHandler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def handle_any(self):
            clen = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(clen) if clen > 0 else b""
            headers = {
                k: v for k, v in self.headers.items()
                if k.lower() not in ("host", "connection", "accept-encoding")
            }
            headers["Connection"] = "close"
            try:
                with closing(http.client.HTTPConnection("127.0.0.1", backend_port, timeout=180)) as conn:
                    conn.request(self.command, self.path, body=body or None, headers=headers)
                    with conn.getresponse() as up:
                        self.send_response(up.status)
                        is_stream = self.path.startswith("/v1/synthesize") and up.status == 200
                        for k, v in up.getheaders():
                            lk = k.lower()
                            if lk in ("connection", "transfer-encoding", "server", "date"):
                                continue
                            if is_stream and lk == "content-length":
                                continue
                            self.send_header(k, v)
                        if is_stream:
                            self.send_header("Transfer-Encoding", "chunked")
                            self.send_header("Connection", "close")
                            self.end_headers()
                            while True:
                                chunk = up.read(4096)
                                if not chunk:
                                    break
                                self.wfile.write(f"{len(chunk):x}\r\n".encode("ascii") + chunk + b"\r\n")
                                self.wfile.flush()
                            self.wfile.write(b"0\r\n\r\n")
                            self.wfile.flush()
                        else:
                            raw = up.read()
                            self.send_header("Content-Length", str(len(raw)))
                            self.send_header("Connection", "close")
                            self.end_headers()
                            self.wfile.write(raw)
                            self.wfile.flush()
            except Exception:
                self.close_connection = True

        do_GET = do_POST = do_PUT = do_DELETE = do_HEAD = handle_any

    return StreamingProxyHandler


class ThreadingHTTPServerReuse(http.server.ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True


def start_https_proxy(
    stack: ExitStack, backend_port: int, cert_pem: Path, cert_key: Path, bind_host: str = "127.0.0.1"
) -> int:
    https_port = free_port()
    srv = ThreadingHTTPServerReuse((bind_host, https_port), make_streaming_proxy(backend_port))
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=str(cert_pem), keyfile=str(cert_key))
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    stack.callback(srv.shutdown)
    stack.callback(srv.server_close)
    return https_port


def start_triton(stack: ExitStack, name: str, repo_dir: Path, image: str) -> int:
    port = free_port()
    subprocess.run(["docker", "rm", "-f", name], capture_output=True)
    cmd = [
        "docker", "run", "-d", "--rm",
        "--name", name,
        "--gpus", "all",
        "-p", f"127.0.0.1:{port}:8000",
        "-v", f"{repo_dir}:/models:ro",
        image,
        "tritonserver",
        "--model-repository=/models",
        "--model-control-mode=none",
        "--disable-auto-complete-config",
        "--strict-readiness=true",
        "--allow-grpc=false",
        "--allow-metrics=false",
        "--log-verbose=0",
    ]
    subprocess.run(cmd, check=True, capture_output=True)
    stack.callback(lambda: subprocess.run(["docker", "rm", "-f", name], capture_output=True))
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        try:
            with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=2)) as c:
                c.request("GET", "/v2/health/ready")
                with c.getresponse() as r:
                    if r.status == 200:
                        return port
        except Exception:
            pass
        time.sleep(0.5)
    logs = subprocess.run(["docker", "logs", "--tail", "40", name], capture_output=True, text=True).stdout
    raise RuntimeError(f"Triton {name} failed to become ready:\n{logs}")


def start_holos_server(
    stack: ExitStack,
    run_dir: Path,
    server_bin: Path,
    assets_dir: Path,
    ort_lib: Path,
    token: str,
    backend: str,
    triton_port: Optional[int] = None,
    triton_batch: Optional[int] = None,
    threads: int = 4,
    tag: str = "srv",
) -> Tuple[int, Dict[str, Any]]:
    port = free_port()
    tok_file = run_dir / f"token_{tag}"
    tok_file.write_text(token, encoding="utf-8")
    os.chmod(tok_file, 0o600)
    spool = run_dir / f"spool_{tag}"
    spool.mkdir(parents=True, exist_ok=True)
    log_path = run_dir / f"server_{tag}.log"
    log_f = stack.enter_context(log_path.open("w", encoding="utf-8"))

    cmd = [
        str(server_bin),
        "--assets", str(assets_dir),
        "--ort-library", str(ort_lib),
        "--bind", "127.0.0.1",
        "--port", str(port),
        "--token-file", str(tok_file),
        "--threads", str(threads),
        "--backend", backend,
        "--timing-diagnostics",
    ]
    if triton_port is not None:
        cmd += ["--triton-url", f"http://127.0.0.1:{triton_port}"]
    if triton_batch is not None:
        cmd += ["--triton-decoder-batch", str(triton_batch)]

    env = dict(os.environ, HOLOS_OFFLINE="1", HOLOS_TIMING_DIAGNOSTICS="1", TMPDIR=str(spool))
    proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT, env=env)
    stack.callback(stop_proc, proc)

    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"holos-reader-server ({tag}) exited early: {log_path.read_text()[-1000:]}")
        try:
            with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=2)) as c:
                c.request("GET", "/v1/capabilities", headers={"Authorization": f"Bearer {token}"})
                with c.getresponse() as r:
                    if r.status == 200:
                        caps = json.loads(r.read().decode("utf-8"))
                        return port, caps
        except Exception:
            pass
        time.sleep(0.25)
    raise RuntimeError(f"holos-reader-server ({tag}) timed out waiting for /v1/capabilities")


def fetch_server_timings(backend_port: int, token: str) -> Dict[str, Any]:
    with closing(http.client.HTTPConnection("127.0.0.1", backend_port, timeout=5)) as c:
        c.request("GET", "/v1/diagnostics/timings", headers={"Authorization": f"Bearer {token}"})
        with c.getresponse() as r:
            if r.status != 200:
                return {"error_status": r.status}
            return json.loads(r.read().decode("utf-8"))


def diff_server_timings(before: Dict[str, Any], after: Dict[str, Any]) -> List[Dict[str, Any]]:
    b_events = before.get("events", []) if isinstance(before.get("events"), list) else []
    a_events = after.get("events", []) if isinstance(after.get("events"), list) else []
    if len(a_events) >= len(b_events):
        return a_events[len(b_events):]
    return a_events


def https_synthesize(host: str, https_port: int, token: str, text: str, request_id: str) -> Dict[str, Any]:
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    body = json.dumps({"text": text, "speed": 1.0}, ensure_ascii=False).encode("utf-8")
    t0 = time.monotonic()
    conn = http.client.HTTPSConnection(host, https_port, timeout=120, context=ctx)
    conn.request(
        "POST",
        "/v1/synthesize",
        body=body,
        headers={
            "Authorization": f"Bearer {token}",
            "Content-Type": "application/json",
            "X-Request-Id": request_id,
        },
    )
    resp = conn.getresponse()
    first_complete_frame_ms = None
    total_bytes = 0
    chunk_reads = 0
    while True:
        chunk = resp.read(4096)
        if not chunk:
            break
        chunk_reads += 1
        total_bytes += len(chunk)
        # First complete PCM16 mono frame = >= 2 bytes
        if first_complete_frame_ms is None and total_bytes >= 2:
            first_complete_frame_ms = (time.monotonic() - t0) * 1000.0
    last_frame_ms = (time.monotonic() - t0) * 1000.0
    status = resp.status
    sample_rate = int(resp.getheader("X-Holos-Sample-Rate") or "24000")
    conn.close()
    pcm_frames = total_bytes // 2
    audio_ms = (pcm_frames / float(sample_rate)) * 1000.0 if pcm_frames > 0 else 0.0
    return {
        "http_status": status,
        "sample_rate": sample_rate,
        "first_complete_client_frame_ms": round(first_complete_frame_ms, 2) if first_complete_frame_ms is not None else None,
        "last_frame_ms": round(last_frame_ms, 2),
        "audio_bytes": total_bytes,
        "pcm_frames": pcm_frames,
        "chunk_reads": chunk_reads,
        "audio_duration_ms": round(audio_ms, 2),
        "sustained_rtf": round(last_frame_ms / audio_ms, 4) if audio_ms > 0 else None,
    }


def https_save_job(host: str, https_port: int, token: str, blocks: List[Tuple[int, str]], request_id: str) -> Dict[str, Any]:
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    payload = {"blocks": [{"id": bid, "text": txt} for bid, txt in blocks]}
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    t0 = time.monotonic()
    with closing(http.client.HTTPSConnection(host, https_port, timeout=60, context=ctx)) as c:
        c.request(
            "POST",
            "/v1/jobs",
            body=body,
            headers={
                "Authorization": f"Bearer {token}",
                "Content-Type": "application/json",
                "X-Request-Id": request_id,
            },
        )
        with c.getresponse() as r:
            st = r.status
            data = json.loads(r.read().decode("utf-8") or "{}")
    if st not in (200, 201, 202) or "id" not in data:
        return {
            "http_status": st,
            "state": "submit_error",
            "last_frame_ms": round((time.monotonic() - t0) * 1000.0, 2),
        }
    jid = data["id"]
    state = data.get("state", "queued")
    while state not in ("ready", "failed", "cancelled") and (time.monotonic() - t0) < 90:
        time.sleep(0.01)
        with closing(http.client.HTTPSConnection(host, https_port, timeout=30, context=ctx)) as c:
            c.request("GET", f"/v1/jobs/{jid}", headers={"Authorization": f"Bearer {token}"})
            with c.getresponse() as r:
                d = json.loads(r.read().decode("utf-8") or "{}")
                state = d.get("state", "unknown")
    ready_ms = round((time.monotonic() - t0) * 1000.0, 2)
    with closing(http.client.HTTPSConnection(host, https_port, timeout=10, context=ctx)) as c:
        c.request("DELETE", f"/v1/jobs/{jid}", headers={"Authorization": f"Bearer {token}"})
        with c.getresponse() as r:
            r.read()
    return {
        "http_status": st,
        "state": state,
        "last_frame_ms": ready_ms,
    }


def append_jsonl(jsonl_path: Path, record: Dict[str, Any]) -> None:
    record["ts_utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    record["passage_sha256"] = PASSAGE_SHA256
    record["passage_chars"] = len(PASSAGE_TEXT)
    with jsonl_path.open("a", encoding="utf-8") as f:
        f.write(json.dumps(record, ensure_ascii=False) + "\n")


def run_mode_in_pair(
    args: argparse.Namespace,
    jsonl_path: Path,
    pair_index: int,
    order_pos: int,
    mode: str,
) -> None:
    is_cuda = mode.startswith("cuda-")
    is_batch = mode == "cuda-batch2"
    token = secrets.token_hex(24)
    tag = f"p{pair_index}_{mode}"
    print(f"=== Pair {pair_index} (pos {order_pos}): {mode} ===", flush=True)

    with ExitStack() as stack:
        triton_port = None
        batch_arg = None
        backend_arg = "cpu"
        if is_cuda:
            backend_arg = "triton-cuda"
            cname = f"holos-w14-p{pair_index}-{'batch2' if is_batch else 'singleton'}"
            repo = args.repo_batch2 if is_batch else args.repo_singleton
            batch_arg = 2 if is_batch else None
            triton_port = start_triton(stack, cname, repo, args.triton_image)

        backend_port, caps = start_holos_server(
            stack,
            args.run_dir,
            args.server_bin,
            args.assets_dir,
            args.ort_lib,
            token,
            backend=backend_arg,
            triton_port=triton_port,
            triton_batch=batch_arg,
            threads=args.threads,
            tag=tag,
        )
        https_port = start_https_proxy(stack, backend_port, args.cert_pem, args.cert_key, bind_host="127.0.0.1")
        recipe = caps.get("live", {}).get("recipe")
        backend_name = caps.get("live", {}).get("backend")
        print(f"  ready: backend={backend_name} recipe={recipe}", flush=True)

        # 1. Live Play isolated: 1 cold + 2 warm
        for rep_idx, (cold_warm, phase_label) in enumerate([("cold", "cold"), ("warm", "warm_1"), ("warm", "warm_2")], start=1):
            req_id = f"w14-p{pair_index}-{mode}-live-{phase_label}"
            t_before = fetch_server_timings(backend_port, token)
            c_res = https_synthesize("127.0.0.1", https_port, token, PASSAGE_TEXT, req_id)
            t_after = fetch_server_timings(backend_port, token)
            new_ev = diff_server_timings(t_before, t_after)
            srv_ev = new_ev[-1] if new_ev else {}
            rec = {
                "request_id": req_id,
                "suite": mode,
                "workload": "live_play_isolated",
                "pair_index": pair_index,
                "order_position": order_pos,
                "rep": rep_idx,
                "cold_warm": cold_warm,
                "phase": phase_label,
                "backend": backend_name,
                "recipe": recipe,
                "route": "host_loopback_https",
                "concurrency": 1,
                "block_ids": [0],
                "count": {"blocks": 1, "requests": 1, "pcm_frames": c_res["pcm_frames"]},
                "clock_domains": {
                    "host_server_monotonic_ms": {
                        "queue_wait_ms": srv_ev.get("queueWaitMs"),
                        "first_server_pcm_ms": srv_ev.get("serverFirstPcmMs"),
                        "synthesis_ms": srv_ev.get("synthesisMs"),
                        "total_ms": srv_ev.get("totalMs"),
                    },
                    "host_client_monotonic_ms": {
                        "first_complete_client_frame_ms": c_res["first_complete_client_frame_ms"],
                        "last_frame_ms": c_res["last_frame_ms"],
                    },
                    "guest_avd_monotonic_ms": None,
                },
                "first_positive_head_ms": None,
                "audio_bytes": c_res["audio_bytes"],
                "audio_duration_ms": c_res["audio_duration_ms"],
                "sustained_rtf": c_res["sustained_rtf"],
                "http_status": c_res["http_status"],
            }
            append_jsonl(jsonl_path, rec)
            print(
                f"  [live {phase_label}] srv_q={srv_ev.get('queueWaitMs')}ms "
                f"srv_1st={srv_ev.get('serverFirstPcmMs'):.2f}ms cli_1st={c_res['first_complete_client_frame_ms']}ms "
                f"last={c_res['last_frame_ms']}ms rtf={c_res['sustained_rtf']}",
                flush=True,
            )

        # 2. Isolated Offline Save (2 blocks: [1, 2])
        req_id = f"w14-p{pair_index}-{mode}-save-isolated"
        t_before = fetch_server_timings(backend_port, token)
        j_res = https_save_job("127.0.0.1", https_port, token, [(1, PASSAGE_P1), (2, PASSAGE_P2)], req_id)
        t_after = fetch_server_timings(backend_port, token)
        new_ev = diff_server_timings(t_before, t_after)
        srv_ev = new_ev[-1] if new_ev else {}
        rec = {
            "request_id": req_id,
            "suite": mode,
            "workload": "offline_save_isolated",
            "pair_index": pair_index,
            "order_position": order_pos,
            "rep": 1,
            "cold_warm": "warm",
            "phase": "warm_1",
            "backend": backend_name,
            "recipe": recipe,
            "route": "host_loopback_https",
            "concurrency": 1,
            "block_ids": [1, 2],
            "count": {"blocks": 2, "requests": 1, "pcm_frames": srv_ev.get("pcmFrames")},
            "clock_domains": {
                "host_server_monotonic_ms": {
                    "queue_wait_ms": srv_ev.get("queueWaitMs"),
                    "first_server_pcm_ms": srv_ev.get("serverFirstPcmMs"),
                    "synthesis_ms": srv_ev.get("synthesisMs"),
                    "total_ms": srv_ev.get("totalMs"),
                },
                "host_client_monotonic_ms": {
                    "first_complete_client_frame_ms": None,
                    "last_frame_ms": j_res["last_frame_ms"],
                },
                "guest_avd_monotonic_ms": None,
            },
            "first_positive_head_ms": None,
            "state": j_res.get("state"),
            "http_status": j_res.get("http_status"),
        }
        append_jsonl(jsonl_path, rec)
        print(
            f"  [save_iso] state={j_res.get('state')} srv_q={srv_ev.get('queueWaitMs')}ms "
            f"srv_1st={srv_ev.get('serverFirstPcmMs')}ms ready={j_res['last_frame_ms']}ms",
            flush=True,
        )

        # 3. Concurrent Live Play + Offline Save (c=2 controlled load)
        req_id = f"w14-p{pair_index}-{mode}-c2-live-save"
        t_before = fetch_server_timings(backend_port, token)
        t_pair0 = time.monotonic()
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as ex:
            fut_save = ex.submit(https_save_job, "127.0.0.1", https_port, token, [(1, PASSAGE_P1), (2, PASSAGE_P2)], req_id + "-save")
            fut_live = ex.submit(https_synthesize, "127.0.0.1", https_port, token, PASSAGE_TEXT, req_id + "-live")
            live_res = fut_live.result()
            save_res = fut_save.result()
        pair_wall_ms = round((time.monotonic() - t_pair0) * 1000.0, 2)
        t_after = fetch_server_timings(backend_port, token)
        new_ev = diff_server_timings(t_before, t_after)
        play_ev = next((e for e in new_ev if e.get("operation") == "play"), {})
        save_ev = next((e for e in new_ev if e.get("operation") == "save"), {})
        rec = {
            "request_id": req_id,
            "suite": mode,
            "workload": "concurrent_live_plus_save",
            "pair_index": pair_index,
            "order_position": order_pos,
            "rep": 1,
            "cold_warm": "warm",
            "phase": "concurrent_c2",
            "backend": backend_name,
            "recipe": recipe,
            "route": "host_loopback_https",
            "concurrency": 2,
            "block_ids": [0, 1, 2],
            "count": {
                "blocks": 3,
                "requests": 2,
                "live_pcm_frames": live_res["pcm_frames"],
                "save_pcm_frames": save_ev.get("pcmFrames"),
            },
            "clock_domains": {
                "host_server_monotonic_ms": {
                    "live_queue_wait_ms": play_ev.get("queueWaitMs"),
                    "live_first_server_pcm_ms": play_ev.get("serverFirstPcmMs"),
                    "live_total_ms": play_ev.get("totalMs"),
                    "save_queue_wait_ms": save_ev.get("queueWaitMs"),
                    "save_first_server_pcm_ms": save_ev.get("serverFirstPcmMs"),
                    "save_total_ms": save_ev.get("totalMs"),
                },
                "host_client_monotonic_ms": {
                    "first_complete_client_frame_ms": live_res["first_complete_client_frame_ms"],
                    "last_frame_ms": live_res["last_frame_ms"],
                    "save_ready_ms": save_res["last_frame_ms"],
                    "pair_wall_ms": pair_wall_ms,
                },
                "guest_avd_monotonic_ms": None,
            },
            "first_positive_head_ms": None,
            "live_sustained_rtf": live_res["sustained_rtf"],
            "live_http_status": live_res["http_status"],
            "save_state": save_res.get("state"),
        }
        append_jsonl(jsonl_path, rec)
        print(
            f"  [c=2] live_1st={live_res['first_complete_client_frame_ms']}ms live_last={live_res['last_frame_ms']}ms "
            f"save_ready={save_res['last_frame_ms']}ms pair_wall={pair_wall_ms}ms",
            flush=True,
        )


def summarize(jsonl_path: Path) -> Dict[str, Any]:
    rows = [json.loads(line) for line in jsonl_path.read_text(encoding="utf-8").splitlines() if line.strip()]

    def stats(vals: List[float]) -> Dict[str, Any]:
        clean = [round(v, 2) for v in vals if v is not None]
        if not clean:
            return {"n": 0, "raw": [], "median": None, "min": None, "max": None}
        return {
            "n": len(clean),
            "raw": clean,
            "median": round(statistics.median(clean), 2),
            "min": min(clean),
            "max": max(clean),
        }

    summary: Dict[str, Any] = {"total_records": len(rows), "by_suite": {}}
    suites = sorted({r["suite"] for r in rows})
    for suite in suites:
        srows = [r for r in rows if r["suite"] == suite]
        live_cold = [r for r in srows if r.get("workload") == "live_play_isolated" and r.get("cold_warm") == "cold"]
        live_warm = [r for r in srows if r.get("workload") == "live_play_isolated" and r.get("cold_warm") == "warm"]
        save_iso = [r for r in srows if r.get("workload") == "offline_save_isolated"]
        c2 = [r for r in srows if r.get("workload") == "concurrent_live_plus_save"]

        summary["by_suite"][suite] = {
            "backend": srows[0].get("backend"),
            "recipe": srows[0].get("recipe"),
            "live_cold": {
                "server_first_pcm_ms": stats([r["clock_domains"]["host_server_monotonic_ms"]["first_server_pcm_ms"] for r in live_cold]),
                "client_first_frame_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["first_complete_client_frame_ms"] for r in live_cold]),
                "client_last_frame_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["last_frame_ms"] for r in live_cold]),
                "sustained_rtf": stats([r.get("sustained_rtf") for r in live_cold]),
            },
            "live_warm": {
                "server_queue_wait_ms": stats([r["clock_domains"]["host_server_monotonic_ms"]["queue_wait_ms"] for r in live_warm]),
                "server_first_pcm_ms": stats([r["clock_domains"]["host_server_monotonic_ms"]["first_server_pcm_ms"] for r in live_warm]),
                "client_first_frame_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["first_complete_client_frame_ms"] for r in live_warm]),
                "client_last_frame_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["last_frame_ms"] for r in live_warm]),
                "sustained_rtf": stats([r.get("sustained_rtf") for r in live_warm]),
            },
            "save_isolated": {
                "server_queue_wait_ms": stats([r["clock_domains"]["host_server_monotonic_ms"]["queue_wait_ms"] for r in save_iso]),
                "server_first_pcm_ms": stats([r["clock_domains"]["host_server_monotonic_ms"]["first_server_pcm_ms"] for r in save_iso]),
                "save_ready_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["last_frame_ms"] for r in save_iso]),
            },
            "concurrent_c2": {
                "live_server_first_pcm_ms": stats([r["clock_domains"]["host_server_monotonic_ms"]["live_first_server_pcm_ms"] for r in c2]),
                "live_client_first_frame_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["first_complete_client_frame_ms"] for r in c2]),
                "live_last_frame_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["last_frame_ms"] for r in c2]),
                "save_ready_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["save_ready_ms"] for r in c2]),
                "pair_wall_ms": stats([r["clock_domains"]["host_client_monotonic_ms"]["pair_wall_ms"] for r in c2]),
            },
        }
    return summary


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Replayable JSONL latency benchmark for HolosReader #229")
    p.add_argument("command", choices=["paired", "summary"], default="paired", nargs="?")
    p.add_argument("--run-dir", type=Path, required=True)
    p.add_argument("--jsonl", type=Path, default=None)
    p.add_argument("--server-bin", type=Path, default=None, help="Path to holos-reader-server binary (required for paired)")
    p.add_argument("--assets-dir", type=Path, default=None, help="Path to pinned Holos ONNX assets directory (required for paired)")
    p.add_argument("--ort-lib", type=Path, default=None, help="Path to libonnxruntime.so (required for paired)")
    p.add_argument("--cert-pem", type=Path, default=None, help="Path to TLS certificate PEM (required for paired)")
    p.add_argument("--cert-key", type=Path, default=None, help="Path to TLS private key PEM (required for paired)")
    p.add_argument("--repo-singleton", type=Path, default=None, help="Path to Triton singleton model repository (required for paired)")
    p.add_argument("--repo-batch2", type=Path, default=None, help="Path to Triton batch-2 model repository (required for paired)")
    p.add_argument("--triton-image", default="nvcr.io/nvidia/tritonserver:26.08-py3")
    p.add_argument("--threads", type=int, default=4)
    p.add_argument("--pairs", type=int, default=3)
    args = p.parse_args()
    if args.command == "paired":
        missing = [
            flag for flag, attr in (
                ("--server-bin", "server_bin"),
                ("--assets-dir", "assets_dir"),
                ("--ort-lib", "ort_lib"),
                ("--cert-pem", "cert_pem"),
                ("--cert-key", "cert_key"),
                ("--repo-singleton", "repo_singleton"),
                ("--repo-batch2", "repo_batch2"),
            )
            if getattr(args, attr) is None
        ]
        if missing:
            p.error(f"paired mode requires: {', '.join(missing)}")
    return args


def main() -> None:
    args = parse_args()
    args.run_dir.mkdir(parents=True, exist_ok=True)
    jsonl_path = args.jsonl or (args.run_dir / "timings_w14.jsonl")

    if args.command == "summary":
        print(json.dumps(summarize(jsonl_path), indent=2))
        return

    jsonl_path.write_text("", encoding="utf-8")
    for p_idx in range(1, args.pairs + 1):
        order = DEFAULT_PAIR_ORDERS[(p_idx - 1) % len(DEFAULT_PAIR_ORDERS)]
        for pos, mode in enumerate(order, start=1):
            run_mode_in_pair(args, jsonl_path, p_idx, pos, mode)

    summary = summarize(jsonl_path)
    (args.run_dir / "summary_paired.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print("=== PAIRED SUMMARY ===", flush=True)
    print(json.dumps(summary, indent=2), flush=True)


if __name__ == "__main__":
    main()
