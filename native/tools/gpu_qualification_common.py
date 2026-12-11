"""Shared helpers for HolosReaderServer Linux GPU vendor qualification harnesses (#48)."""
from __future__ import annotations

import hashlib
import json
import math
import os
import platform
import re
import shutil
import statistics
import struct
import subprocess
import tempfile
import time
import urllib.request
from http.client import HTTPException
from pathlib import Path
from typing import Any

HOLOS_STAGE_MODELS = (
    "encoder.onnx",
    "prosody.onnx",
    "source.onnx",
    "decoder_window.onnx",
)

DEFAULT_UK_CORPUS = (
    "Сьогодні вранці над Дніпром піднявся легкий прозорий туман, а перші промені сонця "
    "повільно освітили старі київські пагорби, тихі вулиці Подолу та золоті бані соборів. "
    "Інженер відкрив ноутбук, перевірив журнал синтезу мовлення й переконався, що кожен "
    "аудіопотік відтворюється рівно, чисто та без жодних затримок."
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def hash_holos_assets(assets_dir: Path) -> dict[str, str]:
    hashes: dict[str, str] = {}
    for name in (*HOLOS_STAGE_MODELS, "speaker-84.f32le"):
        p = assets_dir / name
        if p.is_file():
            hashes[name] = sha256_file(p)
    return hashes


def run_cmd(cmd: list[str], timeout: int = 15) -> dict[str, Any]:
    if not cmd or shutil.which(cmd[0]) is None:
        return {"available": False, "cmd": cmd, "rc": None, "stdout": "", "stderr": "command_not_found"}
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return {
            "available": True,
            "cmd": cmd,
            "rc": r.returncode,
            "stdout": r.stdout.strip(),
            "stderr": r.stderr.strip(),
        }
    except Exception as exc:
        return {"available": True, "cmd": cmd, "rc": -1, "stdout": "", "stderr": str(exc)}


def clean_holos_env(**overrides: str) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("HOLOS_")}
    env.update(overrides)
    return env


def read_vmhwm_kb(pid: int) -> int:
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("VmHWM:"):
                return int(line.split()[1])
    except OSError:
        pass
    return 0


def collect_host_metadata(server_bin: Path, ort_lib: Path, assets_dir: Path) -> dict[str, Any]:
    os_release = {}
    os_rel_path = Path("/etc/os-release")
    if os_rel_path.is_file():
        for line in os_rel_path.read_text().splitlines():
            if "=" in line and not line.startswith("#"):
                k, v = line.split("=", 1)
                os_release[k] = v.strip().strip('"')
    lspci_gpu = run_cmd(["lspci", "-nn"])
    gpu_lines = [
        ln for ln in lspci_gpu.get("stdout", "").splitlines()
        if re.search(r"(VGA|Display|3D controller)", ln, re.IGNORECASE)
    ]
    dri_nodes = sorted(str(p) for p in Path("/dev/dri").glob("renderD*")) if Path("/dev/dri").exists() else []
    return {
        "hostname": platform.node(),
        "kernel": platform.release(),
        "arch": platform.machine(),
        "distro": os_release.get("PRETTY_NAME", "unknown"),
        "pci_gpu_devices": gpu_lines,
        "dri_render_nodes": dri_nodes,
        "kfd_present": Path("/dev/kfd").exists(),
        "server_binary": str(server_bin),
        "server_binary_sha256": sha256_file(server_bin) if server_bin.is_file() else None,
        "ort_library": str(ort_lib),
        "ort_library_sha256": sha256_file(ort_lib) if ort_lib.is_file() else None,
        "ort_ldd": run_cmd(["ldd", str(ort_lib)]) if ort_lib.is_file() else {"available": False},
        "model_hashes": hash_holos_assets(assets_dir),
    }


def pcm16_stats(pcm: bytes, sample_rate: int = 24000) -> dict[str, Any]:
    n = len(pcm) // 2
    samples = struct.unpack(f"<{n}h", pcm)
    sq = sum(s * s for s in samples)
    rms = math.sqrt(sq / n) if n else 0.0
    peak = max(abs(s) for s in samples) if n else 0
    clipped = sum(1 for s in samples if abs(s) >= 32767)
    return {
        "samples": n,
        "duration_s": round(n / float(sample_rate), 4),
        "rms": round(rms, 2),
        "peak": peak,
        "clipped": clipped,
        "sha256_prefix": hashlib.sha256(pcm).hexdigest()[:16],
    }


def _pcm16_format_error(pcm: bytes | None) -> str | None:
    if pcm is None:
        return "missing_pcm"
    if not pcm:
        return "empty_pcm"
    if len(pcm) % 2:
        return "unaligned_pcm"
    return None


def compare_pcm16(ref_pcm: bytes | None, cand_pcm: bytes | None) -> dict[str, Any]:
    errors = {
        f"{backend}_pcm_error": error
        for backend, pcm in (("cpu", ref_pcm), ("gpu", cand_pcm))
        if (error := _pcm16_format_error(pcm)) is not None
    }
    if errors:
        return {"parity_gate_pass": False, **errors}
    assert ref_pcm is not None and cand_pcm is not None
    n_ref = len(ref_pcm) // 2
    n_cand = len(cand_pcm) // 2
    s_ref = struct.unpack(f"<{n_ref}h", ref_pcm)
    s_cand = struct.unpack(f"<{n_cand}h", cand_pcm)
    n_min = min(n_ref, n_cand)
    diff_sq = sum((s_ref[i] - s_cand[i]) ** 2 for i in range(n_min))
    ref_sq = sum(s_ref[i] ** 2 for i in range(n_min))
    rel_rms_diff_pct = round(100.0 * math.sqrt(diff_sq / ref_sq), 2) if ref_sq else 0.0
    max_abs_diff = max(abs(s_ref[i] - s_cand[i]) for i in range(n_min)) if n_min else 0
    ref_peak = max(abs(s) for s in s_ref) if n_ref else 0
    cand_peak = max(abs(s) for s in s_cand) if n_cand else 0
    peak_delta_pct = round(100.0 * abs(ref_peak - cand_peak) / max(1, ref_peak), 3)
    delta_samples = n_cand - n_ref
    if not ref_peak:
        errors["cpu_pcm_error"] = "silent_pcm"
    if not cand_peak:
        errors["gpu_pcm_error"] = "silent_pcm"
    parity_pass = (
        not errors
        and delta_samples == 0
        and rel_rms_diff_pct <= 2.5
        and max_abs_diff <= 1500
        and peak_delta_pct <= 1.5
    )
    return {
        "delta_samples": delta_samples,
        "peak_delta_pct": peak_delta_pct,
        "rel_rms_diff_pct": rel_rms_diff_pct,
        **errors,
        "max_abs_diff": max_abs_diff,
        "parity_gate_pass": parity_pass,
    }


def compare_pcm16_runs(
    cpu_runs: list[bytes | None], gpu_runs: list[bytes | None], *, warm_runs: int
) -> dict[str, Any]:
    runs = [
        {
            "run": idx,
            "kind": "cold" if idx == 0 else "warm",
            **compare_pcm16(
                cpu_runs[idx] if idx < len(cpu_runs) else None,
                gpu_runs[idx] if idx < len(gpu_runs) else None,
            ),
        }
        for idx in range(1 + warm_runs)
    ]
    return {
        "parity_gate_pass": all(run["parity_gate_pass"] for run in runs),
        "runs": runs,
    }


def parse_ort_profile_trace(profile_path: Path, expected_ep: str) -> dict[str, Any]:
    """Parse an ONNX Runtime Chrome-trace profile JSON to extract EP placement and CPU fallback nodes."""
    events = json.loads(profile_path.read_text())
    provider_counts: dict[str, int] = {}
    cpu_fallback_nodes: list[str] = []
    vendor_nodes = 0
    total_node_events = 0
    for ev in events:
        if ev.get("cat") != "Node":
            continue
        total_node_events += 1
        args = ev.get("args") or {}
        provider = args.get("provider", "unknown")
        provider_counts[provider] = provider_counts.get(provider, 0) + 1
        if provider == expected_ep:
            vendor_nodes += 1
        elif provider == "CPUExecutionProvider":
            cpu_fallback_nodes.append(str(ev.get("name", "unnamed")))
    inference_trace_present = total_node_events > 0
    placement_proven = inference_trace_present and vendor_nodes > 0 and len(cpu_fallback_nodes) == 0
    return {
        "expected_ep": expected_ep,
        "total_node_events": total_node_events,
        "inference_trace_present": inference_trace_present,
        "vendor_ep_node_count": vendor_nodes,
        "cpu_fallback_node_count": len(cpu_fallback_nodes),
        "cpu_fallback_nodes_sample": cpu_fallback_nodes[:20],
        "provider_distribution": provider_counts,
        "placement_proven": placement_proven,
    }


def _resolve_dynamic_dim(dim: Any, name: str, axis: int) -> int:
    if isinstance(dim, int) and dim > 0:
        return dim
    lower = name.lower()
    if axis == 0:
        return 1
    if "speaker" in lower or "style" in lower or "embed" in lower:
        return 256 if axis == 1 else 1
    if "length" in lower or "len" in lower:
        return 1
    if "mel" in lower or "f0" in lower or "pitch" in lower:
        return 80 if axis == 1 else 16
    return 16


def _build_stage_feed_inputs(sess: Any) -> dict[str, Any]:
    """Build representative typed tensors for a single stage inference pass before end_profiling()."""
    try:
        import numpy as np  # type: ignore
    except Exception:
        np = None

    feed: dict[str, Any] = {}
    for inp in sess.get_inputs():
        name = str(getattr(inp, "name", "input"))
        raw_shape = getattr(inp, "shape", None) or [1]
        shape = [_resolve_dynamic_dim(d, name, idx) for idx, d in enumerate(raw_shape)]
        ort_type = str(getattr(inp, "type", "tensor(float)")).lower()
        is_length = "len" in name.lower()
        if np is not None:
            if "int64" in ort_type:
                val = np.full(shape, 16 if is_length else 1, dtype=np.int64)
            elif "int32" in ort_type:
                val = np.full(shape, 16 if is_length else 1, dtype=np.int32)
            elif "bool" in ort_type:
                val = np.ones(shape, dtype=np.bool_)
            elif "float16" in ort_type:
                val = np.full(shape, 0.1, dtype=np.float16)
            else:
                val = np.full(shape, 0.1, dtype=np.float32)
            feed[name] = val
        else:
            scalar: Any = (16 if is_length else 1) if "int" in ort_type else (True if "bool" in ort_type else 0.1)
            arr: Any = scalar
            for dim in reversed(shape):
                arr = [arr for _ in range(dim)]
            feed[name] = arr
    return feed


def evaluate_stage_placement_gate(graph_placement: dict[str, Any]) -> dict[str, Any]:
    """Verify all 4 required Holos stages executed inference on the target EP with zero CPU fallbacks."""
    stages = graph_placement.get("stages") or {}
    missing_stages: list[str] = []
    unexecuted_stages: list[str] = []
    cpu_fallback_stages: list[str] = []
    unproven_stages: list[str] = []

    for model_name in HOLOS_STAGE_MODELS:
        st = stages.get(model_name)
        if not isinstance(st, dict):
            missing_stages.append(model_name)
            continue
        trace = st.get("profile_trace") or {}
        if not st.get("session_created") or not st.get("inference_executed") or not trace.get("inference_trace_present"):
            unexecuted_stages.append(model_name)
            continue
        if int(trace.get("cpu_fallback_node_count", 0)) > 0:
            cpu_fallback_stages.append(model_name)
        if not trace.get("placement_proven", False):
            unproven_stages.append(model_name)

    all_stages_placed = (
        not missing_stages
        and not unexecuted_stages
        and not cpu_fallback_stages
        and not unproven_stages
    )
    return {
        "all_stages_placed": all_stages_placed,
        "required_stages": list(HOLOS_STAGE_MODELS),
        "missing_stages": missing_stages,
        "unexecuted_stages": unexecuted_stages,
        "cpu_fallback_stages": cpu_fallback_stages,
        "unproven_stages": unproven_stages,
    }


def probe_ort_graph_placement(
    assets_dir: Path,
    provider_name: str,
    provider_options: dict[str, Any],
) -> dict[str, Any]:
    """Run Python onnxruntime with profiling + stage inference on all 4 Holos stages before closing profiles."""
    try:
        import onnxruntime as ort  # type: ignore
    except Exception as exc:
        return {
            "available": False,
            "reason": f"python_onnxruntime_unavailable: {exc}",
            "stages": {},
        }

    avail_eps = list(ort.get_available_providers())
    if provider_name not in avail_eps:
        return {
            "available": False,
            "ort_python_version": getattr(ort, "__version__", "unknown"),
            "available_providers": avail_eps,
            "reason": f"provider_not_in_python_ort: {provider_name}",
            "stages": {},
        }

    stages: dict[str, Any] = {}
    with tempfile.TemporaryDirectory(prefix="holos-ort-prof-") as td:
        for model_name in HOLOS_STAGE_MODELS:
            model_path = assets_dir / model_name
            if not model_path.is_file():
                stages[model_name] = {"session_created": False, "inference_executed": False, "error": "missing_model"}
                continue
            try:
                so = ort.SessionOptions()
                so.enable_profiling = True
                so.profile_file_prefix = str(Path(td) / model_name.replace(".onnx", ""))
                so.add_session_config_entry("session.disable_cpu_ep_fallback", "1")
                sess = ort.InferenceSession(
                    str(model_path),
                    sess_options=so,
                    providers=[(provider_name, provider_options)],
                )
                active_eps = list(sess.get_providers())
                feed_inputs = _build_stage_feed_inputs(sess)
                t0 = time.perf_counter()
                sess.run(None, feed_inputs)
                inference_ms = round((time.perf_counter() - t0) * 1000.0, 2)
                prof_file = Path(sess.end_profiling())
                trace = parse_ort_profile_trace(prof_file, provider_name) if prof_file.is_file() else {}
                stages[model_name] = {
                    "active_providers": active_eps,
                    "session_created": True,
                    "inference_executed": True,
                    "inference_duration_ms": inference_ms,
                    "profile_trace": trace,
                }
            except Exception as exc:
                stages[model_name] = {
                    "session_created": False,
                    "inference_executed": False,
                    "error": str(exc),
                }
    return {
        "available": True,
        "ort_python_version": getattr(ort, "__version__", "unknown"),
        "available_providers": avail_eps,
        "provider_options": dict(provider_options),
        "stages": stages,
    }



def benchmark_server_backend(
    server_bin: Path,
    assets_dir: Path,
    ort_lib: Path,
    backend_args: list[str],
    corpus_text: str,
    threads: int = 4,
    warm_runs: int = 3,
    memory_budget_mb: int = 4096,
) -> tuple[dict[str, Any], list[bytes | None]]:
    """Run the backend probe and benchmark, returning metrics and PCM by request index."""
    probe_cmd = [
        str(server_bin),
        "--assets", str(assets_dir),
        "--ort-library", str(ort_lib),
        "--threads", str(threads),
        "--probe",
        *backend_args,
    ]
    probe_proc = subprocess.run(
        probe_cmd, env=clean_holos_env(), capture_output=True, text=True, timeout=180
    )
    if probe_proc.returncode != 0:
        return {
            "status": "FAILED",
            "stage": "probe",
            "rc": probe_proc.returncode,
            "stderr": probe_proc.stderr.strip(),
            "stdout": probe_proc.stdout.strip(),
        }, []

    probe_json = json.loads(probe_proc.stdout.strip())
    token = "holos-gpu-qual-ephemeral-token-0123456789"
    with tempfile.TemporaryDirectory(prefix="holos-qual-") as td:
        tok_file = Path(td) / "token"
        tok_file.write_text(token)
        tok_file.chmod(0o600)
        srv_cmd = [
            str(server_bin),
            "--assets", str(assets_dir),
            "--ort-library", str(ort_lib),
            "--bind", "127.0.0.1",
            "--port", "0",
            "--threads", str(threads),
            "--token-file", str(tok_file),
            "--no-warmup",
            "--memory-budget-mb", str(memory_budget_mb),
            *backend_args,
        ]
        proc = subprocess.Popen(
            srv_cmd,
            env=clean_holos_env(HOLOS_TIMING_DIAGNOSTICS="1", HOLOS_OFFLINE="1"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            assert proc.stdout is not None
            ready = proc.stdout.readline().strip()
            m = re.search(r"127\.0\.0\.1:(\d+)$", ready)
            if not m:
                err = proc.stderr.read().strip() if proc.stderr else ""
                return {"status": "FAILED", "stage": "server_start", "stdout": ready, "stderr": err}, []
            port = int(m.group(1))
            hdrs = {"Authorization": f"Bearer {token}"}

            def get_json(path: str, auth: bool = True) -> dict[str, Any]:
                req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", headers=hdrs if auth else {})
                with urllib.request.urlopen(req, timeout=15) as resp:
                    return json.loads(resp.read().decode())

            healthz = get_json("/healthz", auth=False)
            capabilities = get_json("/v1/capabilities")
            diag_timings = get_json("/v1/diagnostics/timings")
            diag_models = get_json("/v1/diagnostics/models")

            payload = json.dumps({"text": corpus_text, "speed": 1.0}).encode()
            runs: list[dict[str, Any]] = []
            pcm_runs: list[bytes | None] = []
            for idx in range(1 + warm_runs):
                t0 = time.perf_counter()
                ttfb_ms: float | None = None
                chunks: list[bytes] = []
                req = urllib.request.Request(
                    f"http://127.0.0.1:{port}/v1/synthesize",
                    data=payload,
                    headers={**hdrs, "Content-Type": "application/json"},
                    method="POST",
                )
                request_error = None
                try:
                    with urllib.request.urlopen(req, timeout=120) as resp:
                        while buf := resp.read(4096):
                            if ttfb_ms is None:
                                ttfb_ms = (time.perf_counter() - t0) * 1000.0
                            chunks.append(buf)
                except (OSError, HTTPException) as exc:
                    request_error = str(exc)
                total_ms = (time.perf_counter() - t0) * 1000.0
                pcm = b"".join(chunks) if request_error is None else None
                pcm_runs.append(pcm)
                run = {
                    "run": idx,
                    "kind": "cold" if idx == 0 else "warm",
                    "ttfb_ms": round(ttfb_ms or 0.0, 2),
                    "total_ms": round(total_ms, 2),
                    "rtf": None,
                }
                if error := _pcm16_format_error(pcm):
                    run["pcm_error"] = error
                    if request_error is not None:
                        run["request_error"] = request_error
                else:
                    assert pcm is not None
                    st = pcm16_stats(pcm)
                    run.update(st, rtf=round((total_ms / 1000.0) / max(1e-6, st["duration_s"]), 4))
                runs.append(run)
            peak_rss_kb = read_vmhwm_kb(proc.pid)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)

    warm = [run for run in runs if run["kind"] == "warm" and run["rtf"] is not None]
    complete = all("pcm_error" not in run for run in runs)
    return {
        "status": "PASS" if complete else "FAILED",
        "probe": probe_json,
        "healthz": healthz,
        "capabilities_live": {
            "backend": capabilities["live"]["backend"],
            "device": capabilities["live"]["device"],
            "recipe": capabilities["live"]["recipe"],
        },
        "diagnostics_timings": {
            "backend": diag_timings["backend"],
            "device": diag_timings["device"],
            "offlineBackend": diag_timings.get("offlineBackend"),
            "offlineDevice": diag_timings.get("offlineDevice"),
        },
        "diagnostics_models": {
            "generation": diag_models["generation"],
            "profileId": diag_models["profileId"],
            "liveRecipe": diag_models["liveRecipe"],
            "withinBudget": diag_models["withinBudget"],
        },
        "cold": runs[0],
        "warm_median_ttfb_ms": round(statistics.median(r["ttfb_ms"] for r in warm), 2) if warm else None,
        "warm_median_total_ms": round(statistics.median(r["total_ms"] for r in warm), 2) if warm else None,
        "warm_median_rtf": round(statistics.median(r["rtf"] for r in warm), 4) if warm else None,
        "bitwise_deterministic": complete and all(pcm == pcm_runs[0] for pcm in pcm_runs),
        "peak_rss_kb": peak_rss_kb,
        "runs": runs,
    }, pcm_runs
