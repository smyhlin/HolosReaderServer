#!/usr/bin/env python3
"""Local/private Docker verification harness for HolosReaderServer (#23).

Verifies:
1. Local image digests, architecture, and bundled notices/licenses.
2. Unauthenticated /healthz probe and authenticated /v1/capabilities.
3. Upgrade (prior -> candidate) and rollback (candidate -> prior) against a
   shared persistent private volume, checking Save Audio SHA-256 parity and
   clean spool cleanup on graceful stop.
4. ONNX add-ons variant binary smoke (--help) and /healthz probe.

Strictly local/private: never logs in to or pushes to any container registry.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import secrets
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path


def run(cmd: list[str], *, check: bool = True, capture: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        check=check,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
    )


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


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


def wait_healthz(base_url: str, deadline_s: float = 30.0) -> tuple[int, bytes, float]:
    t0 = time.monotonic()
    last_err = None
    while time.monotonic() - t0 < deadline_s:
        try:
            code, _, body = http_req(f"{base_url}/healthz", timeout=3.0)
            if code == 200:
                return code, body, time.monotonic() - t0
        except Exception as exc:  # noqa: BLE001
            last_err = exc
        time.sleep(0.2)
    raise RuntimeError(f"/healthz did not become ready within {deadline_s}s: {last_err}")


def inspect_image(tag: str) -> dict:
    proc = run(["docker", "image", "inspect", tag])
    info = json.loads(proc.stdout)[0]
    return {
        "tag": tag,
        "id": info["Id"],
        "repo_digests": info.get("RepoDigests", []),
        "size_bytes": info["Size"],
        "os": info["Os"],
        "architecture": info["Architecture"],
        "created": info["Created"],
        "user": info.get("Config", {}).get("User", ""),
        "entrypoint": info.get("Config", {}).get("Entrypoint", []),
    }


def start_container(
    *,
    name: str,
    image: str,
    port: int,
    models_dir: Path,
    token_file: Path,
    persist_dir: Path,
) -> None:
    run(["docker", "rm", "-f", name], check=False)
    cmd = [
        "docker",
        "run",
        "-d",
        "--name",
        name,
        "--read-only",
        "--tmpfs",
        "/tmp:rw,noexec,nosuid,size=64m",
        "-p",
        f"127.0.0.1:{port}:8787",
        "--user",
        f"{os.getuid()}:{os.getgid()}",
        "--mount",
        f"type=bind,src={models_dir},dst=/models,readonly",
        "--mount",
        f"type=bind,src={token_file},dst=/run/holos-token,readonly",
        "--mount",
        f"type=bind,src={persist_dir},dst=/data",
        "-e",
        "HOLOS_TOKEN_FILE=/run/holos-token",
        "-e",
        "HOLOS_OFFLINE=1",
        "-e",
        "TMPDIR=/data/spool",
        "-e",
        "HOLOS_WARMUP=0",
        image,
    ]
    run(cmd)


def stop_container(name: str) -> None:
    run(["docker", "stop", "-t", "10", name], check=False)
    run(["docker", "rm", "-f", name], check=False)


def exercise_save_and_cache(
    *,
    base_url: str,
    token: str,
    cache_subdir: Path,
) -> dict:
    unauth_code, _, _ = http_req(f"{base_url}/v1/capabilities")
    if unauth_code != 401:
        raise RuntimeError(f"Expected 401 without token, got {unauth_code}")

    cap_code, _, cap_body = http_req(f"{base_url}/v1/capabilities", token=token)
    if cap_code != 200:
        raise RuntimeError(f"Expected 200 on /v1/capabilities, got {cap_code}: {cap_body!r}")
    caps = json.loads(cap_body)
    recipe = caps["offline"]["recipe"]

    job_id = secrets.token_hex(16)
    payload = json.dumps(
        {
            "config": {"recipe": recipe, "speed": 1.0},
            "chapters": [
                {
                    "id": 3,
                    "blocks": [
                        {"id": 2, "text": "Привіт, тестовий контейнер."},
                        {"id": 7, "text": "Перевірка збереження та відкату."},
                    ],
                }
            ],
        },
        ensure_ascii=False,
    ).encode("utf-8")

    put_code, _, put_body = http_req(
        f"{base_url}/v1/jobs/{job_id}",
        method="PUT",
        token=token,
        body=payload,
        content_type="application/json",
    )
    if put_code != 202:
        raise RuntimeError(f"Expected 202 on PUT job, got {put_code}: {put_body!r}")

    deadline = time.monotonic() + 90.0
    job_status = None
    while time.monotonic() < deadline:
        st_code, _, st_body = http_req(f"{base_url}/v1/jobs/{job_id}", token=token)
        if st_code != 200:
            raise RuntimeError(f"Job poll failed: {st_code} {st_body!r}")
        job_status = json.loads(st_body)
        if job_status["state"] in ("ready", "failed", "cancelled"):
            break
        time.sleep(0.15)
    if not job_status or job_status["state"] != "ready":
        raise RuntimeError(f"Job did not become ready: {job_status}")

    cache_subdir.mkdir(parents=True, exist_ok=True)
    artifacts: dict[str, dict] = {}
    for name in ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready"):
        code, hdrs, data = http_req(
            f"{base_url}/v1/jobs/{job_id}/chapters/3/{name}",
            token=token,
            timeout=30.0,
        )
        if code != 200:
            raise RuntimeError(f"Artifact download {name} failed: {code}")
        digest = sha256_bytes(data)
        hdr_digest = hdrs.get("x-holos-content-sha256", "")
        if hdr_digest != digest:
            raise RuntimeError(f"Header SHA-256 mismatch for {name}: {hdr_digest} != {digest}")
        out_path = cache_subdir / name
        out_path.write_bytes(data)
        artifacts[name] = {"bytes": len(data), "sha256": digest}

    del_code, _, _ = http_req(f"{base_url}/v1/jobs/{job_id}", method="DELETE", token=token)
    if del_code not in (200, 202, 204):
        raise RuntimeError(f"Unexpected DELETE status: {del_code}")

    return {
        "recipe": recipe,
        "job_id": job_id,
        "artifacts": artifacts,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--prior-image", required=True)
    ap.add_argument("--base-image", required=True)
    ap.add_argument("--onnx-image", required=True)
    ap.add_argument("--models-dir", required=True)
    ap.add_argument("--work-dir", required=True)
    ap.add_argument("--port", type=int, default=18787)
    ap.add_argument("--out-json", required=True)
    args = ap.parse_args()

    work_dir = Path(args.work_dir).resolve()
    if work_dir.exists():
        shutil.rmtree(work_dir)
    persist_dir = work_dir / "persist"
    spool_dir = persist_dir / "spool"
    spool_dir.mkdir(parents=True, exist_ok=True)
    os.chmod(persist_dir, 0o700)
    os.chmod(spool_dir, 0o700)

    token = secrets.token_hex(24)
    token_file = work_dir / "token.txt"
    token_file.write_text(token + "\n", encoding="utf-8")
    os.chmod(token_file, 0o600)

    models_dir = Path(args.models_dir).resolve()
    base_url = f"http://127.0.0.1:{args.port}"
    report: dict = {
        "images": {
            "prior": inspect_image(args.prior_image),
            "base": inspect_image(args.base_image),
            "onnx": inspect_image(args.onnx_image),
        },
        "steps": {},
    }

    # Check bundled docs/notices inside the base image
    notices_proc = run(
        [
            "docker",
            "run",
            "--rm",
            "--network",
            "none",
            "--entrypoint",
            "/bin/sh",
            args.base_image,
            "-c",
            "ls -1 /usr/share/doc/holos-reader /usr/share/doc/holos-reader/onnxruntime",
        ]
    )
    report["bundled_notices"] = [line for line in notices_proc.stdout.splitlines() if line.strip()]

    # Verify --help smoke on both variants with --network none
    for label, img, ep in [
        ("base_help", args.base_image, None),
        ("onnx_main_help", args.onnx_image, None),
        ("onnx_emotion_help", args.onnx_image, "/usr/local/bin/holos-reader-server-local-emotion"),
    ]:
        cmd = ["docker", "run", "--rm", "--network", "none"]
        if ep:
            cmd += ["--entrypoint", ep]
        cmd += [img, "--help"]
        p = run(cmd)
        report["steps"][label] = {"exit_code": p.returncode}

    containers_used = ["c18-docker-prior", "c18-docker-upgrade", "c18-docker-rollback", "c18-docker-onnx"]
    try:
        # 1. Prior container -> populate persistent volume
        start_container(
            name="c18-docker-prior",
            image=args.prior_image,
            port=args.port,
            models_dir=models_dir,
            token_file=token_file,
            persist_dir=persist_dir,
        )
        hz_code, hz_body, hz_s = wait_healthz(base_url)
        prior_res = exercise_save_and_cache(
            base_url=base_url,
            token=token,
            cache_subdir=persist_dir / "client_cache" / "prior",
        )
        stop_container("c18-docker-prior")
        leftover_prior = [p.name for p in spool_dir.iterdir()]
        report["steps"]["prior_container"] = {
            "healthz_code": hz_code,
            "healthz_body": hz_body.decode("utf-8", errors="replace").strip(),
            "healthz_ready_s": round(hz_s, 3),
            "save": prior_res,
            "spool_leftover_after_stop": leftover_prior,
        }

        # 2. Upgrade container -> mount same persistent volume
        start_container(
            name="c18-docker-upgrade",
            image=args.base_image,
            port=args.port,
            models_dir=models_dir,
            token_file=token_file,
            persist_dir=persist_dir,
        )
        hz_code, hz_body, hz_s = wait_healthz(base_url)
        # Verify prior persistent files survived untouched
        prior_survived = {
            name: sha256_file(persist_dir / "client_cache" / "prior" / name)
            for name in ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready")
        }
        upgrade_res = exercise_save_and_cache(
            base_url=base_url,
            token=token,
            cache_subdir=persist_dir / "client_cache" / "upgrade",
        )
        stop_container("c18-docker-upgrade")
        leftover_upgrade = [p.name for p in spool_dir.iterdir()]
        report["steps"]["upgrade_container"] = {
            "healthz_code": hz_code,
            "healthz_body": hz_body.decode("utf-8", errors="replace").strip(),
            "healthz_ready_s": round(hz_s, 3),
            "prior_cache_sha256_verified": prior_survived == {
                k: v["sha256"] for k, v in prior_res["artifacts"].items()
            },
            "save": upgrade_res,
            "sha256_parity_with_prior": upgrade_res["artifacts"] == prior_res["artifacts"],
            "spool_leftover_after_stop": leftover_upgrade,
        }

        # 3. Rollback to prior container -> mount same persistent volume
        start_container(
            name="c18-docker-rollback",
            image=args.prior_image,
            port=args.port,
            models_dir=models_dir,
            token_file=token_file,
            persist_dir=persist_dir,
        )
        hz_code, hz_body, hz_s = wait_healthz(base_url)
        upgrade_survived = {
            name: sha256_file(persist_dir / "client_cache" / "upgrade" / name)
            for name in ("chapter.wav", "chapter.wav.idx", "chapter.wav.ready")
        }
        rollback_res = exercise_save_and_cache(
            base_url=base_url,
            token=token,
            cache_subdir=persist_dir / "client_cache" / "rollback",
        )
        stop_container("c18-docker-rollback")
        leftover_rollback = [p.name for p in spool_dir.iterdir()]
        report["steps"]["rollback_container"] = {
            "healthz_code": hz_code,
            "healthz_body": hz_body.decode("utf-8", errors="replace").strip(),
            "healthz_ready_s": round(hz_s, 3),
            "upgrade_cache_sha256_verified": upgrade_survived == {
                k: v["sha256"] for k, v in upgrade_res["artifacts"].items()
            },
            "save": rollback_res,
            "sha256_parity_with_prior": rollback_res["artifacts"] == prior_res["artifacts"],
            "spool_leftover_after_stop": leftover_rollback,
        }

        # 4. ONNX add-ons image /healthz + /v1/capabilities probe
        start_container(
            name="c18-docker-onnx",
            image=args.onnx_image,
            port=args.port,
            models_dir=models_dir,
            token_file=token_file,
            persist_dir=persist_dir,
        )
        hz_code, hz_body, hz_s = wait_healthz(base_url)
        cap_code, _, cap_body = http_req(f"{base_url}/v1/capabilities", token=token)
        stop_container("c18-docker-onnx")
        leftover_onnx = [p.name for p in spool_dir.iterdir()]
        report["steps"]["onnx_variant_runtime"] = {
            "healthz_code": hz_code,
            "healthz_body": hz_body.decode("utf-8", errors="replace").strip(),
            "healthz_ready_s": round(hz_s, 3),
            "capabilities_code": cap_code,
            "spool_leftover_after_stop": leftover_onnx,
        }
    finally:
        for cname in containers_used:
            stop_container(cname)

    out_path = Path(args.out_json)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
