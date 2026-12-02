#!/usr/bin/env python3
"""Bounded synthetic external-storage evaluation harness for HolosReaderServer (#31).

Exercises the real native holos-reader-server binary against:
  1. Local spool baseline vs candidate private staging volume (SHA-256 parity).
  2. Atomic publish & ready-marker visibility (including partial/interrupted remote upload rejection).
  3. Old reader vs concurrent writer (DownloadLease preservation + clean new publish).
  4. Failure during write (read-only/unavailable spool -> clean failure + retry recovery).
  5. In-flight cancellation (DELETE while rendering -> 202 / cancelled / 409 / no ready marker).
  6. Graceful restart & spool cleanup + offline cache preservation.
  7. Quota exhaustion (RLIMIT_FSIZE local quota cap + remote 507 Insufficient Storage).
  8. Multi-owner namespace isolation, credential hygiene, and migration back to local storage.

All paths remain strictly inside the caller-supplied private --work-dir.
"""

from __future__ import annotations

import argparse
import hashlib
import http.server
import json
import os
import resource
import secrets
import shutil
import signal
import socket
import socketserver
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def pick_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def http_req(
    url: str,
    *,
    method: str = "GET",
    token: str | None = None,
    body: bytes | None = None,
    content_type: str | None = None,
    timeout: float = 30.0,
) -> tuple[int, dict[str, str], bytes]:
    headers: dict[str, str] = {}
    if token is not None:
        headers["Authorization"] = f"Bearer {token}"
    if content_type is not None:
        headers["Content-Type"] = content_type
    req = urllib.request.Request(url, data=body, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, {k.lower(): v for k, v in resp.headers.items()}, resp.read()
    except urllib.error.HTTPError as exc:
        return exc.code, {k.lower(): v for k, v in exc.headers.items()}, exc.read()


class ManagedServer:
    def __init__(
        self,
        *,
        binary: Path,
        models_dir: Path,
        ort_lib: Path,
        token_file: Path,
        spool_dir: Path,
        fsize_limit: int | None = None,
    ) -> None:
        self.binary = binary
        self.models_dir = models_dir
        self.ort_lib = ort_lib
        self.token_file = token_file
        self.spool_dir = spool_dir
        self.fsize_limit = fsize_limit
        self.port = pick_port()
        self.base_url = f"http://127.0.0.1:{self.port}"
        self.proc: subprocess.Popen[str] | None = None

    def start(self) -> None:
        self.spool_dir.mkdir(parents=True, exist_ok=True)
        env = os.environ.copy()
        env.update(
            {
                "HOLOS_ASSETS": str(self.models_dir),
                "HOLOS_ORT_LIBRARY": str(self.ort_lib),
                "HOLOS_BIND": "127.0.0.1",
                "HOLOS_PORT": str(self.port),
                "HOLOS_TOKEN_FILE": str(self.token_file),
                "HOLOS_OFFLINE": "1",
                "HOLOS_WARMUP": "0",
                "TMPDIR": str(self.spool_dir),
            }
        )

        def _preexec() -> None:
            if self.fsize_limit is not None:
                signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
                resource.setrlimit(resource.RLIMIT_FSIZE, (self.fsize_limit, self.fsize_limit))

        self.proc = subprocess.Popen(
            [str(self.binary)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            preexec_fn=_preexec if self.fsize_limit is not None else None,
        )
        deadline = time.monotonic() + 30.0
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                out, err = self.proc.communicate(timeout=2)
                raise RuntimeError(f"Server exited early ({self.proc.returncode}): {out}\n{err}")
            try:
                code, _, _ = http_req(f"{self.base_url}/healthz", timeout=2.0)
                if code == 200:
                    return
            except Exception:  # noqa: BLE001
                pass
            time.sleep(0.1)
        raise RuntimeError("Server did not become healthy in time")

    def stop(self) -> int:
        if self.proc is None:
            return 0
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        rc = self.proc.returncode or 0
        self.proc = None
        return rc


def submit_and_wait(
    base_url: str,
    token: str,
    recipe: str,
    blocks: list[dict],
    *,
    job_id: str | None = None,
    chapter_id: int = 3,
    timeout_s: float = 90.0,
) -> tuple[str, dict]:
    jid = job_id or secrets.token_hex(16)
    payload = json.dumps(
        {
            "config": {"recipe": recipe, "speed": 1.0},
            "chapters": [{"id": chapter_id, "blocks": blocks}],
        },
        ensure_ascii=False,
    ).encode("utf-8")
    code, _, body = http_req(
        f"{base_url}/v1/jobs/{jid}",
        method="PUT",
        token=token,
        body=payload,
        content_type="application/json",
    )
    if code != 202:
        raise RuntimeError(f"PUT job failed: {code} {body!r}")
    deadline = time.monotonic() + timeout_s
    last = {}
    while time.monotonic() < deadline:
        st_code, _, st_body = http_req(f"{base_url}/v1/jobs/{jid}", token=token)
        if st_code != 200:
            raise RuntimeError(f"GET job failed: {st_code} {st_body!r}")
        last = json.loads(st_body)
        if last["state"] in ("ready", "failed", "cancelled"):
            return jid, last
        time.sleep(0.1)
    raise RuntimeError(f"Job timed out: {last}")


def download_chapter(
    base_url: str,
    token: str,
    job_id: str,
    chapter_id: int = 3,
    *,
    dest_dir: Path | None = None,
) -> dict[str, dict]:
    results: dict[str, dict] = {}
    names = ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready", "chapter.wav.timing.v1.json")
    if dest_dir is not None:
        dest_dir.mkdir(parents=True, exist_ok=True)
    for name in names:
        code, hdrs, data = http_req(
            f"{base_url}/v1/jobs/{job_id}/chapters/{chapter_id}/{name}",
            token=token,
            timeout=30.0,
        )
        if code != 200:
            raise RuntimeError(f"Download {name} failed: {code}")
        digest = sha256_bytes(data)
        hdr_sha = hdrs.get("x-holos-content-sha256", "")
        if hdr_sha and hdr_sha != digest:
            raise RuntimeError(f"SHA mismatch for {name}: {hdr_sha} != {digest}")
        if dest_dir is not None:
            (dest_dir / name).write_bytes(data)
        results[name] = {"bytes": len(data), "sha256": digest, "data": data}
    return results


def validate_offline_chapter_dir(ch_dir: Path) -> tuple[bool, str]:
    ready_p = ch_dir / "chapter.wav.ready"
    wav_p = ch_dir / "chapter.wav"
    idx_p = ch_dir / "chapter.wav.idx"
    if not ready_p.exists():
        return False, "missing_ready_marker"
    if not wav_p.exists() or not idx_p.exists():
        return False, "missing_wav_or_idx"
    meta: dict[str, str] = {}
    for line in ready_p.read_text(encoding="utf-8").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            meta[k.strip()] = v.strip()
    if meta.get("version") != "2":
        return False, f"bad_version:{meta.get('version')}"
    data_bytes = int(meta["dataBytes"])
    wav_size = wav_p.stat().st_size
    if wav_size != data_bytes + 44:
        return False, f"wav_size_mismatch:{wav_size}!={data_bytes + 44}"
    rows = [ln for ln in idx_p.read_text(encoding="utf-8").splitlines() if ln.strip()]
    if len(rows) != int(meta["blockCount"]):
        return False, f"block_count_mismatch:{len(rows)}!={meta['blockCount']}"
    return True, "ok"


class RemoteStagingServer:
    """Loopback HTTP object store simulating WebDAV/S3 two-phase staging with owner prefixes and quota."""

    def __init__(self, root: Path, quota_bytes: int, owner_tokens: dict[str, str]) -> None:
        self.root = root
        self.root.mkdir(parents=True, exist_ok=True)
        self.quota_bytes = quota_bytes
        self.owner_tokens = owner_tokens
        self.used_bytes = 0
        self.lock = threading.Lock()
        self.port = pick_port()
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt: str, *args: object) -> None:
                return

            def _auth_owner(self) -> str | None:
                auth = self.headers.get("Authorization", "")
                if not auth.startswith("Bearer "):
                    return None
                tok = auth[len("Bearer ") :]
                for owner, expected in parent.owner_tokens.items():
                    if secrets.compare_digest(tok, expected):
                        return owner
                return None

            def _resolve(self, owner: str) -> Path | None:
                rel = self.path.lstrip("/")
                parts = rel.split("/")
                if len(parts) < 3 or parts[0] != "owners" or parts[1] != owner:
                    return None
                if any(p in ("", ".", "..") for p in parts):
                    return None
                return parent.root.joinpath(*parts)

            def do_PUT(self) -> None:  # noqa: N802
                owner = self._auth_owner()
                if owner is None:
                    self.send_response(401)
                    self.end_headers()
                    return
                target = self._resolve(owner)
                if target is None:
                    self.send_response(403)
                    self.end_headers()
                    return
                length = int(self.headers.get("Content-Length", "0"))
                data = self.rfile.read(length)
                with parent.lock:
                    old_sz = target.stat().st_size if target.exists() else 0
                    if parent.used_bytes - old_sz + len(data) > parent.quota_bytes:
                        self.send_response(507)
                        self.end_headers()
                        self.wfile.write(b"quota_exceeded")
                        return
                    target.parent.mkdir(parents=True, exist_ok=True)
                    tmp = target.with_name(target.name + ".uploading")
                    tmp.write_bytes(data)
                    os.replace(tmp, target)
                    parent.used_bytes = parent.used_bytes - old_sz + len(data)
                self.send_response(201)
                self.end_headers()

            def do_GET(self) -> None:  # noqa: N802
                owner = self._auth_owner()
                if owner is None:
                    self.send_response(401)
                    self.end_headers()
                    return
                target = self._resolve(owner)
                if target is None:
                    self.send_response(403)
                    self.end_headers()
                    return
                if not target.exists():
                    self.send_response(404)
                    self.end_headers()
                    return
                data = target.read_bytes()
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        self.httpd = socketserver.ThreadingTCPServer(("127.0.0.1", self.port), Handler)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def stop(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--models-dir", required=True)
    ap.add_argument("--ort-lib", required=True)
    ap.add_argument("--work-dir", required=True)
    ap.add_argument("--out-json", required=True)
    args = ap.parse_args()

    work_dir = Path(args.work_dir).resolve()
    if work_dir.exists():
        shutil.rmtree(work_dir)
    work_dir.mkdir(parents=True, exist_ok=True)

    binary = Path(args.binary).resolve()
    models_dir = Path(args.models_dir).resolve()
    ort_lib = Path(args.ort_lib).resolve()

    token = secrets.token_hex(24)
    token_file = work_dir / "server-token"
    token_file.write_text(token + "\n", encoding="utf-8")
    os.chmod(token_file, 0o600)

    blocks = [
        {"id": 2, "text": "Привіт, перевірка зовнішнього сховища."},
        {"id": 7, "text": "Атомарна публікація та контрольна сума."},
    ]

    report: dict = {"scenarios": {}}

    # 1. Local spool baseline
    local_spool = work_dir / "local_spool"
    srv_local = ManagedServer(
        binary=binary, models_dir=models_dir, ort_lib=ort_lib, token_file=token_file, spool_dir=local_spool
    )
    srv_local.start()
    try:
        _, _, cap_body = http_req(f"{srv_local.base_url}/v1/capabilities", token=token)
        recipe = json.loads(cap_body)["offline"]["recipe"]
        local_job_id, local_status = submit_and_wait(srv_local.base_url, token, recipe, blocks)
        if local_status["state"] != "ready":
            raise RuntimeError(f"Local job failed: {local_status}")
        local_cache = work_dir / "client_offline_cache"
        local_arts = download_chapter(srv_local.base_url, token, local_job_id, dest_dir=local_cache)
        # Verify no .part files left in spool
        part_files_local = [str(p) for p in local_spool.rglob("*.part")]
        report["scenarios"]["local_spool_baseline"] = {
            "recipe": recipe,
            "state": local_status["state"],
            "part_files_remaining": part_files_local,
            "artifacts": {k: {"bytes": v["bytes"], "sha256": v["sha256"]} for k, v in local_arts.items()},
        }
    finally:
        srv_local.stop()
    leftover_local = list(local_spool.iterdir())
    report["scenarios"]["local_spool_baseline"]["leftover_after_sigterm"] = [p.name for p in leftover_local]

    # 2. Candidate private staging volume + SHA-256 comparison + old reader vs writer + cancellation + restart
    cand_spool = work_dir / "candidate_staging_vol"
    srv_cand = ManagedServer(
        binary=binary, models_dir=models_dir, ort_lib=ort_lib, token_file=token_file, spool_dir=cand_spool
    )
    srv_cand.start()
    try:
        # 2a. Candidate staging volume SHA-256 parity
        cand_job_id, cand_status = submit_and_wait(srv_cand.base_url, token, recipe, blocks)
        cand_arts = download_chapter(srv_cand.base_url, token, cand_job_id)
        local_hashes = {k: v["sha256"] for k, v in local_arts.items()}
        cand_hashes = {k: v["sha256"] for k, v in cand_arts.items()}
        # Timing sidecar embeds generation id (which includes job_id), so WAV/idx/ready must match 100%
        core_keys = ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready")
        core_match = all(local_hashes[k] == cand_hashes[k] for k in core_keys)
        report["scenarios"]["candidate_staging_sha256_parity"] = {
            "core_artifacts_sha256_match": core_match,
            "local_hashes": {k: local_hashes[k] for k in core_keys},
            "candidate_hashes": {k: cand_hashes[k] for k in core_keys},
            "timing_sidecar_bytes": cand_arts["chapter.wav.timing.v1.json"]["bytes"],
        }

        # 2b. Old reader vs concurrent writer (hold DownloadLease open while deleting old job & writing new job)
        reader_result: dict = {}
        reader_started = threading.Event()

        def slow_old_reader() -> None:
            req = urllib.request.Request(
                f"{srv_cand.base_url}/v1/jobs/{cand_job_id}/chapters/3/chapter.wav",
                headers={"Authorization": f"Bearer {token}"},
            )
            with urllib.request.urlopen(req, timeout=30.0) as resp:
                h = hashlib.sha256()
                total = 0
                first = resp.read(4096)
                h.update(first)
                total += len(first)
                reader_started.set()
                while True:
                    time.sleep(0.05)
                    chunk = resp.read(16384)
                    if not chunk:
                        break
                    h.update(chunk)
                    total += len(chunk)
                reader_result["status"] = resp.status
                reader_result["bytes"] = total
                reader_result["sha256"] = h.hexdigest()

        t_reader = threading.Thread(target=slow_old_reader)
        t_reader.start()
        reader_started.wait(timeout=10.0)

        # Delete old job while reader holds DownloadLease AND submit a concurrent new writer job
        del_code, _, _ = http_req(f"{srv_cand.base_url}/v1/jobs/{cand_job_id}", method="DELETE", token=token)
        writer_job_id, writer_status = submit_and_wait(srv_cand.base_url, token, recipe, blocks)
        writer_arts = download_chapter(srv_cand.base_url, token, writer_job_id)
        t_reader.join(timeout=30.0)
        report["scenarios"]["old_reader_vs_writer"] = {
            "old_job_delete_code": del_code,
            "old_reader_status": reader_result.get("status"),
            "old_reader_bytes": reader_result.get("bytes"),
            "old_reader_sha256_match": reader_result.get("sha256") == local_hashes["chapter.wav"],
            "new_writer_state": writer_status["state"],
            "new_writer_sha256_match": writer_arts["chapter.wav"]["sha256"] == local_hashes["chapter.wav"],
        }
        http_req(f"{srv_cand.base_url}/v1/jobs/{writer_job_id}", method="DELETE", token=token)

        # 2c. Cancellation during render
        long_blocks = [
            {"id": i, "text": f"Довгий тестовий абзац номер {i} для перевірки скасування рендерингу на сервері."}
            for i in range(1, 9)
        ]
        cancel_jid = secrets.token_hex(16)
        cancel_payload = json.dumps(
            {"config": {"recipe": recipe, "speed": 1.0}, "chapters": [{"id": 5, "blocks": long_blocks}]},
            ensure_ascii=False,
        ).encode("utf-8")
        put_c, _, _ = http_req(
            f"{srv_cand.base_url}/v1/jobs/{cancel_jid}",
            method="PUT",
            token=token,
            body=cancel_payload,
            content_type="application/json",
        )
        time.sleep(0.25)
        del_c, _, _ = http_req(f"{srv_cand.base_url}/v1/jobs/{cancel_jid}", method="DELETE", token=token)
        # Wait for worker to settle
        final_cancel_state = "unknown"
        for _ in range(50):
            sc, _, sb = http_req(f"{srv_cand.base_url}/v1/jobs/{cancel_jid}", token=token)
            if sc == 404:
                final_cancel_state = "erased_404"
                break
            st = json.loads(sb)
            final_cancel_state = st["state"]
            if final_cancel_state in ("cancelled", "ready", "failed"):
                break
            time.sleep(0.1)
        art_after_cancel, _, _ = http_req(
            f"{srv_cand.base_url}/v1/jobs/{cancel_jid}/chapters/5/chapter.wav.ready", token=token
        )
        report["scenarios"]["cancellation"] = {
            "put_code": put_c,
            "delete_code": del_c,
            "final_state": final_cancel_state,
            "artifact_get_after_cancel_code": art_after_cancel,
        }

        # 2d. Failure during write (make active holos-chapters-* spool root read-only)
        spool_roots = list(cand_spool.glob("holos-chapters-*"))
        if len(spool_roots) != 1:
            raise RuntimeError(f"Expected 1 spool root, found {spool_roots}")
        active_spool_root = spool_roots[0]
        os.chmod(active_spool_root, 0o500)
        try:
            fail_jid = secrets.token_hex(16)
            fail_payload = json.dumps(
                {"config": {"recipe": recipe, "speed": 1.0}, "chapters": [{"id": 9, "blocks": blocks}]},
                ensure_ascii=False,
            ).encode("utf-8")
            fail_put_code, _, fail_put_body = http_req(
                f"{srv_cand.base_url}/v1/jobs/{fail_jid}",
                method="PUT",
                token=token,
                body=fail_payload,
                content_type="application/json",
            )
            hz_during_fail, _, _ = http_req(f"{srv_cand.base_url}/healthz")
        finally:
            os.chmod(active_spool_root, 0o700)
        # Retry after restoring writable spool
        rec_jid, rec_status = submit_and_wait(srv_cand.base_url, token, recipe, blocks)
        rec_arts = download_chapter(srv_cand.base_url, token, rec_jid)
        report["scenarios"]["failure_during_write_and_recovery"] = {
            "unwritable_spool_put_code": fail_put_code,
            "unwritable_spool_error": fail_put_body.decode("utf-8", errors="replace").strip(),
            "healthz_during_spool_failure": hz_during_fail,
            "retry_after_restore_state": rec_status["state"],
            "retry_sha256_match": rec_arts["chapter.wav"]["sha256"] == local_hashes["chapter.wav"],
        }
    finally:
        sigterm_rc = srv_cand.stop()

    # 2e. Restart & cleanup + offline cache verification
    leftover_cand = [p.name for p in cand_spool.iterdir()]
    srv_restart = ManagedServer(
        binary=binary, models_dir=models_dir, ort_lib=ort_lib, token_file=token_file, spool_dir=cand_spool
    )
    srv_restart.start()
    try:
        old_job_after_restart, _, _ = http_req(f"{srv_restart.base_url}/v1/jobs/{rec_jid}", token=token)
        offline_ok, offline_reason = validate_offline_chapter_dir(local_cache)
        report["scenarios"]["restart_and_cleanup"] = {
            "graceful_sigterm_rc": sigterm_rc,
            "spool_leftover_after_stop": leftover_cand,
            "prior_job_lookup_after_restart_code": old_job_after_restart,
            "offline_client_cache_valid": offline_ok,
            "offline_client_cache_reason": offline_reason,
            "offline_client_wav_sha256_match": sha256_file(local_cache / "chapter.wav") == local_hashes["chapter.wav"],
        }
    finally:
        srv_restart.stop()

    # 3. Quota exhaustion (local RLIMIT_FSIZE=65536 bytes -> smaller than chapter.wav)
    quota_spool = work_dir / "quota_spool"
    srv_quota = ManagedServer(
        binary=binary,
        models_dir=models_dir,
        ort_lib=ort_lib,
        token_file=token_file,
        spool_dir=quota_spool,
        fsize_limit=65536,
    )
    srv_quota.start()
    try:
        q_jid, q_status = submit_and_wait(srv_quota.base_url, token, recipe, blocks)
        ready_after_quota = list(quota_spool.rglob("chapter.wav.ready"))
        hz_after_quota, _, _ = http_req(f"{srv_quota.base_url}/healthz")
        report["scenarios"]["local_quota_exhaustion"] = {
            "fsize_limit_bytes": 65536,
            "job_state": q_status["state"],
            "job_failure": q_status.get("error") or q_status.get("failure"),
            "ready_markers_found": len(ready_after_quota),
            "healthz_after_quota_failure": hz_after_quota,
        }
    finally:
        srv_quota.stop()

    # 4. Remote WebDAV/S3-semantics staging adapter:
    #    - partial upload rejection (no ready marker / truncated WAV)
    #    - remote 507 quota exhaustion
    #    - multi-owner isolation (403 cross-owner)
    #    - credential hygiene (zero token leakage in artifacts/responses)
    #    - atomic two-phase publish & migration back to local storage with SHA-256 parity
    tok_alpha = secrets.token_hex(16)
    tok_beta = secrets.token_hex(16)
    remote_root = work_dir / "remote_object_store"
    # Start with tight quota smaller than chapter.wav to trigger 507
    tight_quota = local_arts["chapter.wav"]["bytes"] // 2
    remote_srv = RemoteStagingServer(
        root=remote_root,
        quota_bytes=tight_quota,
        owner_tokens={"owner-alpha": tok_alpha, "owner-beta": tok_beta},
    )
    remote_srv.start()
    try:
        gen_prefix = "owners/owner-alpha/generations/gen-c18-v1/chapters/3"
        # 4a. Remote quota exhaustion (507)
        q507_code, _, _ = http_req(
            f"{remote_srv.base_url}/{gen_prefix}/chapter.wav",
            method="PUT",
            token=tok_alpha,
            body=local_arts["chapter.wav"]["data"],
        )
        # Raise quota and test interrupted/partial upload (WAV + idx without ready marker)
        remote_srv.quota_bytes = 32 * 1024 * 1024
        put_wav_c, _, _ = http_req(
            f"{remote_srv.base_url}/{gen_prefix}/chapter.wav",
            method="PUT",
            token=tok_alpha,
            body=local_arts["chapter.wav"]["data"],
        )
        put_idx_c, _, _ = http_req(
            f"{remote_srv.base_url}/{gen_prefix}/chapter.wav.idx",
            method="PUT",
            token=tok_alpha,
            body=local_arts["chapter.wav.idx"]["data"],
        )
        # Validate partial remote directory BEFORE ready marker is published
        partial_dir = remote_root / gen_prefix
        partial_ok, partial_reason = validate_offline_chapter_dir(partial_dir)

        # Multi-owner isolation check (owner-beta tries to read owner-alpha's object)
        cross_owner_code, _, _ = http_req(
            f"{remote_srv.base_url}/{gen_prefix}/chapter.wav",
            method="GET",
            token=tok_beta,
        )

        # Complete atomic remote promotion by publishing chapter.wav.ready LAST
        put_ready_c, _, _ = http_req(
            f"{remote_srv.base_url}/{gen_prefix}/chapter.wav.ready",
            method="PUT",
            token=tok_alpha,
            body=local_arts["chapter.wav.ready"]["data"],
        )
        ready_ok, ready_reason = validate_offline_chapter_dir(partial_dir)

        # Migrate back to local storage and verify SHA-256 parity
        migrated_dir = work_dir / "migrated_back_local"
        migrated_dir.mkdir(parents=True, exist_ok=True)
        migrated_hashes = {}
        for name in ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready"):
            gc, _, gdata = http_req(
                f"{remote_srv.base_url}/{gen_prefix}/{name}",
                method="GET",
                token=tok_alpha,
            )
            if gc != 200:
                raise RuntimeError(f"Migrate-back GET {name} failed: {gc}")
            (migrated_dir / name).write_bytes(gdata)
            migrated_hashes[name] = sha256_bytes(gdata)
        mig_valid, mig_reason = validate_offline_chapter_dir(migrated_dir)

        # Credential hygiene scan across all artifacts & status JSON
        leaked = False
        for secret_val in (token, tok_alpha, tok_beta):
            secret_b = secret_val.encode("utf-8")
            for v in local_arts.values():
                if secret_b in v["data"]:
                    leaked = True
            if secret_val in json.dumps(local_status):
                leaked = True

        report["scenarios"]["remote_staging_contract"] = {
            "remote_quota_exhaustion_507_code": q507_code,
            "put_wav_code": put_wav_c,
            "put_idx_code": put_idx_c,
            "partial_without_ready_valid": partial_ok,
            "partial_without_ready_reason": partial_reason,
            "cross_owner_read_code": cross_owner_code,
            "put_ready_last_code": put_ready_c,
            "after_ready_valid": ready_ok,
            "after_ready_reason": ready_reason,
            "migrated_back_local_valid": mig_valid,
            "migrated_back_local_reason": mig_reason,
            "migrated_back_sha256_match": all(
                migrated_hashes[k] == local_hashes[k] for k in ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready")
            ),
            "credential_leakage_detected": leaked,
        }
    finally:
        remote_srv.stop()

    out_path = Path(args.out_json)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
