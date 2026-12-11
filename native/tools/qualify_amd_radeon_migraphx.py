#!/usr/bin/env python3
"""Operator-runnable AMD Radeon MIGraphX EP qualification harness (Server #48).

Captures:
- Selected HIP ordinal, Radeon product name, and PCI/DRM/KFD identity evidence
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
import ctypes
from ctypes.util import find_library
import datetime
import json
import os
import re
import stat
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


def collect_selected_hip_device(device_id: int) -> dict[str, Any]:
    """Resolve the requested ordinal through HIP, not through the rocm-smi card order."""
    evidence: dict[str, Any] = {
        "ordinal": device_id,
        "name": None,
        "pci_bdf": None,
        "vendor": None,
        "render_node": None,
        "render_access": False,
        "kfd_access": False,
    }
    try:
        runtime = find_library("amdhip64") or "libamdhip64.so"
        try:
            hip = ctypes.CDLL(runtime)
        except OSError:
            hip = ctypes.CDLL("/opt/rocm/lib/libamdhip64.so")
        # HIP C API: hipError_t hipDeviceGetName(char*, int, hipDevice_t)
        # and hipDeviceGetPCIBusId(char*, int, int). hipDevice_t is an int.
        # The BDF is domain:bus:device.function with room for its NUL terminator.
        for symbol, field, size in (
            ("hipDeviceGetName", "name", 256),
            ("hipDeviceGetPCIBusId", "pci_bdf", 32),
        ):
            query = getattr(hip, symbol)
            query.argtypes = (ctypes.POINTER(ctypes.c_char), ctypes.c_int, ctypes.c_int)
            query.restype = ctypes.c_int
            buffer = ctypes.create_string_buffer(size)
            rc = query(buffer, len(buffer), device_id)
            if rc != 0:
                raise ValueError(f"{symbol} failed with HIP status {rc}")
            evidence[field] = buffer.value.decode("utf-8").strip()
        bdf = re.fullmatch(r"([0-9a-f]{4,8}):([0-9a-f]{2}:[0-9a-f]{2}\.[0-7])", evidence["pci_bdf"], re.IGNORECASE)
        if not bdf:
            raise ValueError(f"HIP returned an invalid PCI BDF: {evidence['pci_bdf']!r}")
        evidence["pci_bdf"] = f"{int(bdf[1], 16):04x}:{bdf[2].lower()}"
        device = Path("/sys/bus/pci/devices") / evidence["pci_bdf"]
        evidence["vendor"] = (device / "vendor").read_text().strip().lower()
        evidence["pci_virtual_function"] = (device / "physfn").is_symlink()
        for entry in sorted((device / "drm").glob("renderD*")):
            node = Path("/dev/dri") / entry.name
            evidence["render_node"] = str(node)
            try:
                info = node.stat()
                sysfs_dev = (entry / "dev").read_text().strip()
            except OSError:
                continue
            if (
                stat.S_ISCHR(info.st_mode)
                and sysfs_dev == f"{os.major(info.st_rdev)}:{os.minor(info.st_rdev)}"
                and os.access(node, os.R_OK | os.W_OK)
            ):
                evidence["render_access"] = True
                break
        kfd = Path("/dev/kfd")
        evidence["kfd_access"] = kfd.is_char_device() and os.access(kfd, os.R_OK | os.W_OK)
    except (OSError, AttributeError, ValueError) as exc:
        evidence["error"] = str(exc)
    return evidence


def evaluate_adapter_identity_gate(device: dict[str, Any], device_id: int) -> dict[str, Any]:
    name = device.get("name") or ""
    if device.get("error"):
        reason = device["error"]
    elif not device.get("pci_bdf"):
        reason = "HIP did not establish a PCI BDF"
    elif device.get("vendor") != "0x1002":
        reason = f"PCI vendor {device.get('vendor')!r} is not AMD (0x1002)"
    elif (
        not re.search(r"\bradeon\b", name, re.IGNORECASE)
        or re.search(r"\b(?:instinct|virtual\w*|vgpu|sriov)\b", name, re.IGNORECASE)
        or device.get("pci_virtual_function")
    ):
        reason = f"HIP device {name!r} is not a physical Radeon adapter"
    elif not device.get("render_node") or device.get("render_access") is not True:
        reason = "no accessible DRM render node matches the selected PCI device"
    elif device.get("kfd_access") is not True:
        reason = "/dev/kfd is not an accessible character device"
    else:
        return {"pass": True, "reason": f"HIP ordinal {device_id} selects {name} at {device['pci_bdf']}"}
    return {"pass": False, "reason": f"HIP ordinal {device_id}: {reason}"}


def collect_amd_driver_versions(device_id: int) -> dict[str, Any]:
    rocm_ver_path = Path("/opt/rocm/.info/version")
    rocm_version = rocm_ver_path.read_text().strip() if rocm_ver_path.is_file() else None
    return {
        "rocm_version_file": rocm_version,
        "selected_hip_device": collect_selected_hip_device(device_id),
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
    adapter_gate = evaluate_adapter_identity_gate(driver_info.get("selected_hip_device", {}), args.device_id)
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

    if adapter_gate["pass"] and gpu_ok and parity_ok and neg_ok and all_stages_placed:
        verdict = "HARDWARE_VERIFIED"
    elif adapter_gate["pass"] and gpu_ok and parity_ok and neg_ok:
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
        "adapter_identity_gate": adapter_gate,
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
    print(json.dumps({
        "verdict": verdict,
        "out": str(args.out),
        "gpu_status": gpu_res.get("status"),
        "adapter_identity_gate": adapter_gate,
        "speedup_x": speedup,
    }, indent=2))
    return 0 if verdict == "HARDWARE_VERIFIED" else 1


if __name__ == "__main__":
    sys.exit(main())
