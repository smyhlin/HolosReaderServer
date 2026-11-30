#!/usr/bin/env python3
"""Reproducible Supertonic >30s budget HTTP verification (#46).

Runs against a compiled `holos-reader-server` binary and operator-provided
Supertonic 3 assets (`--assets`) + ONNX Runtime (`--ort-library`).

Covers:
1. Positive >30s passage ending with "веселка":
   - Live POST /v1/synthesize returns >30s PCM (44100 Hz) without silent 30s clamping.
   - Keyed Offline Save PUT /v1/jobs/<key> -> 202 -> ready -> chapter.wav / .idx / .ready (>30s).
   - Same-key retry returns 202; conflicting body returns 409.
   - Short control succeeds.
2. Negative 719-code-point late-segment over-budget failure (3 valid sentences + unbreakable 560-char token):
   - Live POST /v1/synthesize begins streaming valid PCM, then aborts mid-stream (IncompleteRead / truncated)
     with exact received PCM byte count recorded.
   - Offline Save PUT /v1/jobs/<key> -> 202 -> terminal state="failed"; GET chapter.wav.ready and chapter.wav return 409.
3. Early-error control (unbreakable over-budget token at segment 0) and post-failure server health check.
"""

from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import os
import secrets
import struct
import subprocess
import sys
import time
from pathlib import Path


POSITIVE_LONG = (
    "Перше речення довгого тесту перевіряє коректну роботу сегментації без обрізання на тридцятій секунді. "
    "Друге речення продовжує розповідь і додає достатньо складів для впевненого перевищення тридцятисекундного порога. "
    "Третє речення утримує рівний темп мовлення на реальному движку Supertonic третього покоління. "
    "Четверте речення додає ще один спокійний уривок про ранковий вітер над Дніпром і тихий шелест високих дерев. "
    "П'яте речення завершує перевірку довгого абзацу, і в самому кінці звучить контрольна фраза: веселка."
)

NEGATIVE_LATE = (
    "Перше коротке речення для початку потоку. "
    "Друге коротке речення для підтвердження стрімінгу. "
    "Третє речення перед нерозривним токеном. "
    + ("барабан" * 80)
)

NEGATIVE_EARLY = "барабан" * 80


def request_json(port: int, method: str, path: str, token: str, body: dict | None = None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=180)
    headers = {"Authorization": f"Bearer {token}", "Content-Type": "application/json"}
    payload = json.dumps(body, ensure_ascii=False).encode("utf-8") if body is not None else None
    conn.request(method, path, body=payload, headers=headers)
    resp = conn.getresponse()
    raw = resp.read()
    conn.close()
    try:
        parsed = json.loads(raw.decode("utf-8")) if raw else None
    except Exception:
        parsed = raw.decode("utf-8", errors="replace")
    return resp.status, dict(resp.getheaders()), parsed, raw


def request_live(port: int, token: str, text: str, voice: str):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=180)
    payload = json.dumps({"text": text, "voice": voice}, ensure_ascii=False).encode("utf-8")
    headers = {
        "Authorization": f"Bearer {token}",
        "Content-Type": "application/json",
    }
    conn.request("POST", "/v1/synthesize", body=payload, headers=headers)
    resp = conn.getresponse()
    status = resp.status
    resp_headers = dict(resp.getheaders())
    received = bytearray()
    incomplete_err = None
    try:
        while True:
            chunk = resp.read(16384)
            if not chunk:
                break
            received.extend(chunk)
    except http.client.IncompleteRead as e:
        received.extend(e.partial)
        incomplete_err = f"IncompleteRead(partial={len(e.partial)}, expected={e.expected})"
    except Exception as e:
        incomplete_err = f"{type(e).__name__}: {e}"
    finally:
        conn.close()
    return status, resp_headers, bytes(received), incomplete_err


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--assets", required=True)
    ap.add_argument("--ort-library", required=True)
    ap.add_argument("--threads", type=int, default=4)
    args = ap.parse_args()

    token = secrets.token_hex(32)
    env = dict(os.environ, HOLOS_OFFLINE="1", HOLOS_TOKEN=token, HOLOS_MODEL="supertonic-3")
    cmd = [
        args.binary,
        "--assets", args.assets,
        "--ort-library", args.ort_library,
        "--threads", str(args.threads),
        "--port", "0",
    ]
    proc = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        ready = proc.stdout.readline().strip()
        if not ready.startswith("Holos Reader Server "):
            err_tail = proc.stderr.read()[-2000:] if proc.stderr else ""
            raise RuntimeError(f"Gateway not ready: {ready!r} stderr={err_tail}")
        port = int(ready.rsplit(":", 1)[1])

        st, _, caps, _ = request_json(port, "GET", "/v1/capabilities", token)
        assert st == 200 and isinstance(caps, dict), f"Capabilities failed: {st} {caps}"
        live_voice = caps["live"]["voice"]
        sr = int(caps["live"]["sampleRate"])
        offline_recipe = caps["offline"]["recipe"]
        max_cp = int(caps.get("maxTextCodePoints", 2000))
        print(f"CAPABILITIES: voice={live_voice} sr={sr} maxTextCodePoints={max_cp} offline_recipe={offline_recipe}")
        assert sr == 44100, f"Expected 44100 Hz Supertonic, got {sr}"
        assert len(POSITIVE_LONG) < max_cp and len(NEGATIVE_LATE) < max_cp and len(NEGATIVE_EARLY) < max_cp

        # 1. Positive >30s Live
        st, hdrs, pcm, err = request_live(port, token, POSITIVE_LONG, live_voice)
        assert st == 200 and err is None, f"Positive live failed: st={st} err={err}"
        frames = len(pcm) // 2
        dur = frames / sr
        print(f"POSITIVE_LIVE: cp={len(POSITIVE_LONG)} status={st} bytes={len(pcm)} frames={frames} duration_s={dur:.2f}")
        assert frames > 30 * sr, f"Expected >30s audio, got {dur:.2f}s ({frames} frames)"

        # 2. Positive >30s Keyed Offline Save + Retry + 409 Conflict
        job_path = "/v1/jobs/" + secrets.token_hex(16)
        save_body = {
            "blocks": [{"id": 0, "text": POSITIVE_LONG}],
            "config": {"recipe": offline_recipe, "speed": 1},
        }
        st, _, job, _ = request_json(port, "PUT", job_path, token, save_body)
        assert st == 202, f"Save PUT failed: {st} {job}"
        st_retry, _, job_retry, _ = request_json(port, "PUT", job_path, token, save_body)
        assert st_retry == 202 and job_retry["id"] == job["id"], f"Retry mismatch: {st_retry} {job_retry}"
        st_conf, _, _, _ = request_json(
            port, "PUT", job_path, token,
            {"blocks": [{"id": 0, "text": "Інший текст."}], "config": {"recipe": offline_recipe, "speed": 1}},
        )
        assert st_conf == 409, f"Expected 409 on conflict, got {st_conf}"

        st_obj = None
        for _ in range(360):
            st_p, _, st_obj, _ = request_json(port, "GET", job_path, token)
            assert st_p == 200
            if st_obj["state"] in ("ready", "failed"):
                break
            time.sleep(0.25)
        assert st_obj and st_obj["state"] == "ready", f"Positive save did not reach ready: {st_obj}"

        st_w, hdrs_w, _, wav_bytes = request_json(port, "GET", job_path + "/chapter.wav", token)
        st_i, _, _, idx_bytes = request_json(port, "GET", job_path + "/chapter.wav.idx", token)
        st_r, _, _, rdy_bytes = request_json(port, "GET", job_path + "/chapter.wav.ready", token)
        assert st_w == 200 and st_i == 200 and st_r == 200
        assert wav_bytes[:4] == b"RIFF" and wav_bytes[8:12] == b"WAVE"
        assert hdrs_w.get("X-Holos-Content-SHA256") == hashlib.sha256(wav_bytes).hexdigest()
        wav_sr = struct.unpack_from("<I", wav_bytes, 24)[0]
        wav_data = struct.unpack_from("<I", wav_bytes, 40)[0]
        wav_frames = wav_data // 2
        print(f"POSITIVE_SAVE: put=202 retry={st_retry} conflict={st_conf} wav_sr={wav_sr} wav_frames={wav_frames} duration_s={wav_frames/wav_sr:.2f}")
        assert wav_sr == 44100 and wav_frames > 30 * 44100

        # 3. Short control
        st_s, _, pcm_s, err_s = request_live(port, token, "Привіт, веселка.", live_voice)
        assert st_s == 200 and err_s is None and len(pcm_s) > 0
        print(f"SHORT_CONTROL: status={st_s} bytes={len(pcm_s)} frames={len(pcm_s)//2}")

        # 4. Negative late-segment failure: Live
        st_nl, _, pcm_nl, err_nl = request_live(port, token, NEGATIVE_LATE, live_voice)
        print(f"NEGATIVE_LATE_LIVE: cp={len(NEGATIVE_LATE)} status={st_nl} received_pcm_bytes={len(pcm_nl)} frames={len(pcm_nl)//2} stream_err={err_nl}")
        assert st_nl == 200 and len(pcm_nl) > 0 and err_nl is not None, (
            f"Expected mid-stream abort after initial PCM, got st={st_nl} bytes={len(pcm_nl)} err={err_nl}"
        )

        # 5. Negative late-segment failure: Offline Save
        neg_path = "/v1/jobs/" + secrets.token_hex(16)
        neg_body = {
            "blocks": [{"id": 0, "text": NEGATIVE_LATE}],
            "config": {"recipe": offline_recipe, "speed": 1},
        }
        st_ns, _, neg_job, _ = request_json(port, "PUT", neg_path, token, neg_body)
        assert st_ns == 202, f"Expected 202 for late-fail save, got {st_ns} {neg_job}"
        neg_obj = None
        for _ in range(360):
            st_p, _, neg_obj, _ = request_json(port, "GET", neg_path, token)
            assert st_p == 200
            if neg_obj["state"] in ("ready", "failed"):
                break
            time.sleep(0.25)
        assert neg_obj and neg_obj["state"] == "failed", f"Expected state=failed, got {neg_obj}"
        st_rdy, _, _, _ = request_json(port, "GET", neg_path + "/chapter.wav.ready", token)
        st_wav, _, _, _ = request_json(port, "GET", neg_path + "/chapter.wav", token)
        print(f"NEGATIVE_LATE_SAVE: put={st_ns} state={neg_obj['state']} error={neg_obj.get('error') or neg_obj.get('failure')} ready_http={st_rdy} wav_http={st_wav}")
        assert st_rdy == 409 and st_wav == 409, f"Expected 409 for failed artifacts, got ready={st_rdy} wav={st_wav}"

        # 6. Early-error control (over-budget unbreakable token at segment 0)
        st_e, _, pcm_e, err_e = request_live(port, token, NEGATIVE_EARLY, live_voice)
        print(f"EARLY_ERROR_CONTROL: cp={len(NEGATIVE_EARLY)} status={st_e} bytes={len(pcm_e)} err={err_e}")
        assert st_e in (400, 422, 500) and len(pcm_e) < 4096, f"Unexpected early-error response: st={st_e} bytes={len(pcm_e)}"

        # 7. Post-failure recovery check
        st_rec, _, pcm_rec, err_rec = request_live(port, token, "Сервер працює після помилки.", live_voice)
        assert st_rec == 200 and err_rec is None and len(pcm_rec) > 0
        print(f"POST_FAILURE_RECOVERY: status={st_rec} bytes={len(pcm_rec)}")
        print("SUPERTONIC_BUDGET_HTTP: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
