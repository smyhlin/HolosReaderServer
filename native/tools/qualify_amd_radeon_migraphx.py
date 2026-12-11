#!/usr/bin/env python3
"""Operator-runnable AMD Radeon MIGraphX EP qualification harness (Server #48).

Captures:
- Device ID (/dev/kfd, /dev/dri/renderD*, PCI IDs, rocm-smi product/bus/gfx target)
- Driver / runtime versions (kernel, ROCm version, migraphx-driver, amdgpu, ORT SHA-256 + ldd)
- Graph placement evidence & CPU-fallback node counts across all 4 HolosTTS stages
- Model SHA-256 hashes (encoder, prosody, source, decoder_window, speaker-84)
- Same-host CPU (ort-cpu) vs AMD Radeon (ort-migraphx) A/B cold/warm latency, RTF, Peak RSS & VRAM
- Per-request audio parity against matched CPU runs (length, RMS, peak, maximum error), separate from bitwise determinism
- Negative fail-fast controls (invalid --device-id -> rc=2, zero silent CPU fallback)

Never claims physical AMD Radeon qualification without real GPU execution evidence.
"""
from __future__ import annotations

import argparse
import datetime
import json
import subprocess
import sys
from pathlib import Path
from typing import Any

from gpu_qualification_common import (
    DEFAULT_UK_CORPUS,
    benchmark_server_backend,
    clean_holos_env,
    collect_host_metadata,
    compare_pcm16_runs,
    evaluate_stage_placement_gate,
    probe_ort_graph_placement,
    run_cmd,
)


def collect_amd_driver_versions(device_id: int) -> dict[str, Any]:
    rocm_ver_path = Path("/opt/rocm/.info/version")
    rocm_version = rocm_ver_path.read_text().strip() if rocm_ver_path.is_file() else None
    return {
        "rocm_version_file": rocm_version,
        "rocm_smi_info": run_cmd(["rocm-smi", "--showdriverversion", "--showproductname", "--showbus", "--showid", "--json"]),
        "rocm_smi_mem_and_use": run_cmd(["rocm-smi", "--showuse", "--showmemuse", "--showmeminfo", "vram", "--json"]),
        "migraphx_driver_version": run_cmd(["migraphx-driver", "--version"]),
        "rocminfo_summary": run_cmd(["rocminfo"]),
        "target_device_id": device_id,
    }


def run_negative_controls(server_bin: Path, assets_dir: Path, ort_lib: Path) -> list[dict[str, Any]]:
    checks = []
    r_neg = subprocess.run(
        [
            str(server_bin),
            "--backend", "migraphx",
            "--device-id", "-1",
            "--assets", str(assets_dir),
            "--ort-library", str(ort_lib),
            "--probe",
        ],
        env=clean_holos_env(),
        capture_output=True,
        text=True,
        timeout=15,
    )
    checks.append({
        "case": "reject_negative_device_id",
        "rc": r_neg.returncode,
        "stderr": r_neg.stderr.strip(),
        "pass": r_neg.returncode == 2 and "invalid_number" in r_neg.stderr,
    })
    return checks


def main() -> int:
    parser = argparse.ArgumentParser(description="AMD Radeon MIGraphX EP qualification harness for HolosReaderServer (#48)")
    parser.add_argument("--server", type=Path, required=True, help="Path to holos-reader-server built with -DHOLOS_ENABLE_MIGRAPHX=ON")
    parser.add_argument("--assets", type=Path, required=True, help="Path to staged HolosTTS FP32 ONNX assets directory")
    parser.add_argument("--ort-library", type=Path, required=True, help="Path to MIGraphX-enabled libonnxruntime.so")
    parser.add_argument("--device-id", type=int, default=0, help="Explicit AMD ROCm/MIGraphX device index (default: 0)")
    parser.add_argument("--threads", type=int, default=4, help="CPU thread count for same-host baseline and ORT intra-op")
    parser.add_argument("--warm-runs", type=int, default=3, help="Number of warm synthesis runs per backend")
    parser.add_argument("--corpus-file", type=Path, default=None, help="Optional UTF-8 Ukrainian corpus file")
    parser.add_argument("--out", type=Path, required=True, help="Output JSON qualification report path")
    args = parser.parse_args()
    if args.warm_runs < 0:
        parser.error("--warm-runs must be nonnegative")

    corpus = args.corpus_file.read_text(encoding="utf-8").strip() if args.corpus_file else DEFAULT_UK_CORPUS
    host_meta = collect_host_metadata(args.server, args.ort_library, args.assets)
    driver_info = collect_amd_driver_versions(args.device_id)
    neg_controls = run_negative_controls(args.server, args.assets, args.ort_library)

    graph_placement = probe_ort_graph_placement(
        args.assets,
        "MIGraphXExecutionProvider",
        {"device_id": args.device_id, "migraphx_fp16_enable": False},
    )

    cpu_res, cpu_pcm_runs = benchmark_server_backend(
        args.server, args.assets, args.ort_library,
        ["--backend", "ort-cpu"], corpus, threads=args.threads, warm_runs=args.warm_runs,
    )
    gpu_res, gpu_pcm_runs = benchmark_server_backend(
        args.server, args.assets, args.ort_library,
        ["--backend", "migraphx", "--device-id", str(args.device_id)],
        corpus, threads=args.threads, warm_runs=args.warm_runs,
    )
    post_gpu_mem = run_cmd(["rocm-smi", "--showuse", "--showmemuse", "--showmeminfo", "vram", "--json"])

    parity = compare_pcm16_runs(cpu_pcm_runs, gpu_pcm_runs, warm_runs=args.warm_runs)
    speedup = None
    if (
        cpu_res.get("status") == "PASS"
        and gpu_res.get("status") == "PASS"
        and cpu_res.get("warm_median_total_ms")
        and gpu_res.get("warm_median_total_ms")
    ):
        speedup = round(cpu_res["warm_median_total_ms"] / gpu_res["warm_median_total_ms"], 2)

    placement_gate = evaluate_stage_placement_gate(graph_placement)
    all_stages_placed = placement_gate["all_stages_placed"]
    gpu_ok = gpu_res.get("status") == "PASS"
    parity_ok = parity["parity_gate_pass"]
    neg_ok = all(c["pass"] for c in neg_controls)

    if gpu_ok and parity_ok and neg_ok and all_stages_placed:
        verdict = "HARDWARE_VERIFIED"
    elif gpu_ok and parity_ok and neg_ok:
        verdict = "RUNTIME_PASSED_AWAITING_ORT_PROFILE_PROOF"
    else:
        verdict = "HARDWARE_BLOCKED"

    report = {
        "schema_version": 2,
        "vendor": "amd_radeon",
        "provider": "ort-migraphx",
        "target_device_id": args.device_id,
        "timestamp": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "verdict": verdict,
        "host": host_meta,
        "driver_and_runtime": driver_info,
        "post_run_rocm_smi": post_gpu_mem,
        "graph_placement": graph_placement,
        "placement_gate": placement_gate,
        "negative_controls": neg_controls,
        "same_host_cpu_baseline": cpu_res,
        "amd_radeon_migraphx": gpu_res,
        "parity_vs_same_host_cpu": parity,
        "warm_median_speedup_x": speedup,
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"verdict": verdict, "out": str(args.out), "gpu_status": gpu_res.get("status"), "speedup_x": speedup}, indent=2))
    return 0 if verdict == "HARDWARE_VERIFIED" else 1


if __name__ == "__main__":
    sys.exit(main())
