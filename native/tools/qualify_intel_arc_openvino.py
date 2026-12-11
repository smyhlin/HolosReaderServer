#!/usr/bin/env python3
"""Operator-runnable Intel Arc OpenVINO GPU EP qualification harness (Server #48).

Captures:
- Device ID (/dev/dri/renderD*, PCI IDs, OpenVINO GPU device descriptor)
- Driver / runtime versions (kernel, compute-runtime/Level-Zero/OpenCL, OpenVINO, ORT SHA-256 + ldd)
- Graph placement evidence & CPU-fallback node counts across all 4 HolosTTS stages
- Model SHA-256 hashes (encoder, prosody, source, decoder_window, speaker-84)
- Same-host CPU (ort-cpu) vs Intel Arc (ort-openvino-gpu) A/B cold/warm latency, RTF, Peak RSS
- Per-request audio parity against matched CPU runs (length, RMS, peak, maximum error), separate from bitwise determinism
- Negative fail-fast controls (CPU/AUTO/HETERO device rejection -> rc=2)

Never claims physical Intel Arc qualification without selected-adapter identity
and real GPU execution evidence.
"""
from __future__ import annotations

import argparse
import datetime
import json
import re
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
import subprocess


_GPU_SELECTOR = re.compile(r"GPU(?:\.[0-9]+)?")


def collect_intel_driver_versions(ov_device: str) -> dict[str, Any]:
    ov_py: dict[str, Any] = {"available": False}
    try:
        import openvino as ov  # type: ignore

        core = ov.Core()
        devs = list(core.available_devices)
        dev_props: dict[str, Any] = {}
        # Enumeration can expose only "GPU" even when "GPU.0" is queryable.
        # Never substitute another selector when the requested adapter cannot be read.
        if _GPU_SELECTOR.fullmatch(ov_device):
            for key in ("FULL_DEVICE_NAME", "DEVICE_UUID", "DEVICE_ARCHITECTURE", "OPTIMIZATION_CAPABILITIES"):
                try:
                    dev_props[key] = str(core.get_property(ov_device, key))
                except Exception:
                    pass
        ov_py = {
            "available": True,
            "version": getattr(ov, "__version__", "unknown"),
            "available_devices": devs,
            "target_device_properties": dev_props,
        }
    except Exception as exc:
        ov_py = {"available": False, "error": str(exc)}

    sysfs_gt = {}
    for p in sorted(Path("/sys/class/drm").glob("card*/gt_act_freq_mhz")):
        try:
            sysfs_gt[str(p)] = p.read_text().strip()
        except OSError:
            pass

    return {
        "openvino_python": ov_py,
        "clinfo_list": run_cmd(["clinfo", "-l"]),
        "dpkg_intel_gpu": run_cmd(["dpkg-query", "-W", "-f=${Package}=${Version}\n", "intel-opencl-icd", "intel-level-zero-gpu", "level-zero"]),
        "intel_gpu_top_available": run_cmd(["which", "intel_gpu_top"]).get("rc") == 0,
        "sysfs_gt_act_freq_mhz": sysfs_gt,
    }


def evaluate_adapter_identity_gate(ov_device: str, driver_info: dict[str, Any]) -> dict[str, Any]:
    if not _GPU_SELECTOR.fullmatch(ov_device):
        return {"pass": False, "reason": f"{ov_device!r} is not a GPU or GPU.N selector"}

    props = driver_info["openvino_python"].get("target_device_properties", {})
    name = props.get("FULL_DEVICE_NAME", "").strip()
    architecture = props.get("DEVICE_ARCHITECTURE", "")
    vendor = re.search(r"\bvendor\s*[:=]\s*([^\s,;}\]]*)", architecture, re.IGNORECASE)
    if vendor and vendor.group(1).lower() != "0x8086":
        return {"pass": False, "reason": f"{ov_device} architecture reports non-Intel or unknown vendor {vendor.group(1)!r}"}
    if not name:
        return {"pass": False, "reason": f"OpenVINO did not report FULL_DEVICE_NAME for {ov_device}"}
    if not re.match(r"Intel(?:\(R\)|®)?\s+Arc\b", name, re.IGNORECASE):
        return {"pass": False, "reason": f"{ov_device} reports {name!r}, not Intel Arc"}
    return {"pass": True, "reason": f"OpenVINO identifies {ov_device} as {name}"}


def run_negative_controls(server_bin: Path, assets_dir: Path, ort_lib: Path) -> list[dict[str, Any]]:
    checks = []
    for bad_dev in ("CPU", "AUTO", "HETERO:GPU,CPU"):
        r = subprocess.run(
            [
                str(server_bin),
                "--backend", "openvino-gpu",
                "--openvino-device", bad_dev,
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
            "case": f"reject_openvino_device_{bad_dev}",
            "rc": r.returncode,
            "stderr": r.stderr.strip(),
            "pass": r.returncode == 2 and "invalid_ort_openvino_device" in r.stderr,
        })
    return checks


def main() -> int:
    parser = argparse.ArgumentParser(description="Intel Arc OpenVINO GPU EP qualification harness for HolosReaderServer (#48)")
    parser.add_argument("--server", type=Path, required=True, help="Path to holos-reader-server built with -DHOLOS_ENABLE_OPENVINO_GPU=ON")
    parser.add_argument("--assets", type=Path, required=True, help="Path to staged HolosTTS FP32 ONNX assets directory")
    parser.add_argument("--ort-library", type=Path, required=True, help="Path to OpenVINO-enabled libonnxruntime.so")
    parser.add_argument("--openvino-device", default="GPU.0", help="Explicit OpenVINO GPU device selector (e.g. GPU.0)")
    parser.add_argument("--threads", type=int, default=4, help="CPU thread count for same-host baseline and ORT intra-op")
    parser.add_argument("--warm-runs", type=int, default=3, help="Number of warm synthesis runs per backend")
    parser.add_argument("--corpus-file", type=Path, default=None, help="Optional UTF-8 Ukrainian corpus file")
    parser.add_argument("--out", type=Path, required=True, help="Output JSON qualification report path")
    args = parser.parse_args()
    if args.warm_runs < 0:
        parser.error("--warm-runs must be nonnegative")

    corpus = args.corpus_file.read_text(encoding="utf-8").strip() if args.corpus_file else DEFAULT_UK_CORPUS
    host_meta = collect_host_metadata(args.server, args.ort_library, args.assets)
    driver_info = collect_intel_driver_versions(args.openvino_device)
    adapter_identity_gate = evaluate_adapter_identity_gate(args.openvino_device, driver_info)
    neg_controls = run_negative_controls(args.server, args.assets, args.ort_library)

    graph_placement = probe_ort_graph_placement(
        args.assets,
        "OpenVINOExecutionProvider",
        {"device_type": args.openvino_device, "enable_dynamic_shapes": True},
    )

    cpu_res, cpu_pcm_runs = benchmark_server_backend(
        args.server, args.assets, args.ort_library,
        ["--backend", "ort-cpu"], corpus, threads=args.threads, warm_runs=args.warm_runs,
    )
    gpu_res, gpu_pcm_runs = benchmark_server_backend(
        args.server, args.assets, args.ort_library,
        ["--backend", "openvino-gpu", "--openvino-device", args.openvino_device],
        corpus, threads=args.threads, warm_runs=args.warm_runs,
    )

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

    if adapter_identity_gate["pass"] and gpu_ok and parity_ok and neg_ok and all_stages_placed:
        verdict = "HARDWARE_VERIFIED"
    elif adapter_identity_gate["pass"] and gpu_ok and parity_ok and neg_ok:
        verdict = "RUNTIME_PASSED_AWAITING_ORT_PROFILE_PROOF"
    else:
        verdict = "HARDWARE_BLOCKED"

    report = {
        "schema_version": 2,
        "vendor": "intel_arc",
        "provider": "ort-openvino-gpu",
        "target_device": args.openvino_device,
        "timestamp": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "verdict": verdict,
        "host": host_meta,
        "driver_and_runtime": driver_info,
        "adapter_identity_gate": adapter_identity_gate,
        "graph_placement": graph_placement,
        "placement_gate": placement_gate,
        "negative_controls": neg_controls,
        "same_host_cpu_baseline": cpu_res,
        "intel_arc_openvino_gpu": gpu_res,
        "parity_vs_same_host_cpu": parity,
        "warm_median_speedup_x": speedup,
    }
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"verdict": verdict, "out": str(args.out), "gpu_status": gpu_res.get("status"), "speedup_x": speedup}, indent=2))
    return 0 if verdict == "HARDWARE_VERIFIED" else 1


if __name__ == "__main__":
    sys.exit(main())
