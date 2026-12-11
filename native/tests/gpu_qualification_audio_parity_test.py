#!/usr/bin/env python3
"""Exercise both GPU verdict entry points with scripted synthesis transport (#116)."""
from __future__ import annotations

import io
import json
import struct
import sys
import tempfile
import unittest
from contextlib import ExitStack, redirect_stdout
from http.client import IncompleteRead
from pathlib import Path
from subprocess import CompletedProcess
from urllib.error import URLError
from urllib.parse import urlsplit
from unittest.mock import Mock, patch

TOOLS_DIR = Path(__file__).resolve().parent.parent / "tools"
sys.path.insert(0, str(TOOLS_DIR))

import gpu_qualification_common as gqc  # noqa: E402
import qualify_amd_radeon_migraphx as amd  # noqa: E402
import qualify_intel_arc_openvino as intel  # noqa: E402

VENDORS = (
    (intel, "openvino-gpu", "intel_arc_openvino_gpu", "collect_intel_driver_versions"),
    (amd, "migraphx", "amd_radeon_migraphx", "collect_amd_driver_versions"),
)


def wave(peak: int) -> bytes:
    return struct.pack("<4h", peak, -peak, peak // 2, -(peak // 2)) * 520


COLD = wave(6000)
WARM_1 = wave(5000)
WARM_2 = wave(7000)
REFERENCE = (COLD, WARM_1, WARM_2)


def intel_driver_info(name="Intel(R) Arc(TM) A770 Graphics", pci_vendor="0x8086"):
    return {"openvino_python": {
        "available": True,
        "available_devices": ["CPU", "GPU.0"],
        "target_device_properties": {
            "FULL_DEVICE_NAME": name,
            "DEVICE_ARCHITECTURE": f"vendor={pci_vendor}",
        },
    }}


def amd_driver_info(**overrides):
    return {"selected_hip_device": {
        "name": "AMD Radeon RX 7900 XTX",
        "pci_bdf": "0000:03:00.0",
        "vendor": "0x1002",
        "render_node": "/dev/dri/renderD128",
        "render_access": True,
        "kfd_access": True,
        **overrides,
    }}


def run_qualification(vendor, cpu_responses, gpu_responses, *, driver_info=None, placed=True):
    entrypoint, backend, _, driver_query = vendor
    if driver_info is None:
        driver_info = intel_driver_info() if entrypoint is intel else amd_driver_info()
    ports = {"ort-cpu": 31001, backend: 31002}
    synth = {31001: iter(cpu_responses), 31002: iter(gpu_responses)}

    def probe(cmd, **kwargs):
        if not cpu_responses and cmd[cmd.index("--backend") + 1] == "ort-cpu":
            return CompletedProcess(cmd, 1, "", "fixture CPU probe failure")
        return CompletedProcess(cmd, 0, "{}", "")

    def start(cmd, **kwargs):
        port = ports[cmd[cmd.index("--backend") + 1]]
        return Mock(stdout=io.StringIO(f"listening on 127.0.0.1:{port}\n"))

    def urlopen(request, *, timeout):
        url = urlsplit(request.full_url)
        if url.path == "/v1/synthesize":
            response = next(synth[url.port])
            if isinstance(response, Exception):
                raise response
            return io.BytesIO(response)
        return io.BytesIO(json.dumps({
            "/healthz": {},
            "/v1/capabilities": {"live": {"backend": "fixture", "device": "fixture", "recipe": "fixture"}},
            "/v1/diagnostics/timings": {"backend": "fixture", "device": "fixture"},
            "/v1/diagnostics/models": {
                "generation": "fixture", "profileId": "fixture", "liveRecipe": "fixture", "withinBudget": True,
            },
        }[url.path]).encode())

    placement = {"stages": {
        model: {
            "session_created": True,
            "inference_executed": True,
            "profile_trace": {"inference_trace_present": placed, "placement_proven": placed},
        }
        for model in gqc.HOLOS_STAGE_MODELS
    }}
    with ExitStack() as stack:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="holos-gpu-audio-test-")))
        out = root / "report.json"
        argv = [
            entrypoint.__file__, "--server", str(root / "server"), "--assets", str(root),
            "--ort-library", str(root / "ort"), "--warm-runs", str(len(gpu_responses) - 1), "--out", str(out),
        ]
        stack.enter_context(patch.object(sys, "argv", argv))
        stack.enter_context(patch.object(gqc.subprocess, "run", new=probe))
        stack.enter_context(patch.object(gqc.subprocess, "Popen", new=start))
        stack.enter_context(patch.object(gqc.urllib.request, "urlopen", new=urlopen))
        stack.enter_context(patch.object(gqc, "read_vmhwm_kb", return_value=0))
        stack.enter_context(patch.object(entrypoint, "collect_host_metadata", return_value={}))
        stack.enter_context(patch.object(entrypoint, driver_query, return_value=driver_info))
        stack.enter_context(patch.object(entrypoint, "probe_ort_graph_placement", return_value=placement))
        stack.enter_context(patch.object(entrypoint, "run_negative_controls", return_value=[{"pass": True}]))
        stack.enter_context(patch.object(entrypoint, "run_cmd", return_value={}))
        stack.enter_context(redirect_stdout(io.StringIO()))
        rc = entrypoint.main()
        return rc, json.loads(out.read_text(encoding="utf-8"))


class GpuAudioParityTest(unittest.TestCase):
    def assert_verdict(self, rc, report, *, blocked_runs):
        blocked = bool(blocked_runs)
        self.assertEqual(rc, 1 if blocked else 0)
        self.assertEqual(report["verdict"], "HARDWARE_BLOCKED" if blocked else "HARDWARE_VERIFIED")
        parity = report["parity_vs_same_host_cpu"]
        self.assertEqual(parity["parity_gate_pass"], not blocked)
        runs = parity["runs"]
        self.assertEqual([(run["run"], run["kind"]) for run in runs], [(0, "cold"), (1, "warm"), (2, "warm")])
        self.assertEqual([run["run"] for run in runs if not run["parity_gate_pass"]], blocked_runs)
        return runs

    def test_matching_audio_and_ep_placement_do_not_prove_target_adapter(self):
        cases = (
            (VENDORS[0], "Arc", intel_driver_info(), True),
            (VENDORS[0], "NVIDIA", intel_driver_info("NVIDIA GeForce RTX 5090", "0x10de"), False),
            (VENDORS[0], "missing selected GPU properties",
             {"openvino_python": {"available": True, "available_devices": ["CPU", "GPU.0"]}}, False),
            (VENDORS[1], "Radeon", amd_driver_info(), True),
            (VENDORS[1], "Instinct", amd_driver_info(name="AMD Instinct MI300X"), False),
            (VENDORS[1], "missing selected HIP device", {}, False),
            (VENDORS[1], "missing KFD access", amd_driver_info(kfd_access=False), False),
        )
        for vendor, adapter, driver_info, identity_ok in cases:
            for placed in (True, False):
                with self.subTest(backend=vendor[1], adapter=adapter, placed=placed):
                    rc, report = run_qualification(
                        vendor, REFERENCE, REFERENCE, driver_info=driver_info, placed=placed,
                    )
                    self.assertEqual(report[vendor[2]]["status"], "PASS")
                    self.assertIs(report["placement_gate"]["all_stages_placed"], placed)
                    parity = report["parity_vs_same_host_cpu"]
                    self.assertTrue(parity["parity_gate_pass"])
                    self.assertEqual([run["max_abs_diff"] for run in parity["runs"]], [0, 0, 0])
                    gate = report["adapter_identity_gate"]
                    self.assertIs(gate["pass"], identity_ok)
                    self.assertIsInstance(gate["reason"], str)
                    self.assertTrue(gate["reason"].strip())
                    if not identity_ok:
                        expected = "HARDWARE_BLOCKED"
                    elif placed:
                        expected = "HARDWARE_VERIFIED"
                    else:
                        expected = "RUNTIME_PASSED_AWAITING_ORT_PROFILE_PROOF"
                    self.assertEqual(report["verdict"], expected)
                    self.assertEqual(rc, 0 if identity_ok and placed else 1)

    def test_matched_controls_use_cpu_from_same_index(self):
        for vendor in VENDORS:
            with self.subTest(backend=vendor[1]):
                rc, report = run_qualification(vendor, REFERENCE, REFERENCE)
                runs = self.assert_verdict(rc, report, blocked_runs=[])
                self.assertEqual([run["max_abs_diff"] for run in runs], [0, 0, 0])

    def test_in_tolerance_change_does_not_require_bitwise_determinism(self):
        for vendor in VENDORS:
            with self.subTest(backend=vendor[1]):
                rc, report = run_qualification(vendor, (COLD, COLD, COLD), (COLD, wave(6001), COLD))
                runs = self.assert_verdict(rc, report, blocked_runs=[])
                self.assertTrue(report["same_host_cpu_baseline"]["bitwise_deterministic"])
                self.assertFalse(report[vendor[2]]["bitwise_deterministic"])
                self.assertEqual(runs[1]["max_abs_diff"], 1)

    def test_one_bad_warm_response_blocks_qualification(self):
        # The outliers isolate each numerical gate while preserving length and nonzero peak.
        rms_error = struct.pack("<4h", 5000, -5000, 2800, -2800) * 520
        peak_error = struct.pack("<h", 5100) + WARM_1[2:]
        max_error = struct.pack("<h", 3000) + WARM_2[2:]
        cases = (
            ("silent", 1, bytes(len(WARM_1)), "gpu_pcm_error", "silent_pcm"),
            ("truncated", 2, WARM_2[:-2], "delta_samples", -1),
            ("unaligned", 1, WARM_1[:-1], "gpu_pcm_error", "unaligned_pcm"),
            ("rms", 1, rms_error, "rel_rms_diff_pct", 2.5),
            ("peak", 1, peak_error, "peak_delta_pct", 1.5),
            ("max", 2, max_error, "max_abs_diff", 1500),
            ("empty", 1, b"", "gpu_pcm_error", "empty_pcm"),
            ("missing", 1, URLError("fixture missing response"), "gpu_pcm_error", "missing_pcm"),
            ("incomplete HTTP", 1, IncompleteRead(WARM_1[:10]), "gpu_pcm_error", "missing_pcm"),
        )
        for vendor in VENDORS:
            for name, idx, response, metric, expected in cases:
                with self.subTest(backend=vendor[1], fault=name):
                    responses = list(REFERENCE)
                    responses[idx] = response
                    rc, report = run_qualification(vendor, REFERENCE, responses)
                    runs = self.assert_verdict(rc, report, blocked_runs=[idx])
                    if name in ("rms", "peak", "max"):
                        self.assertGreater(runs[idx][metric], expected)
                    else:
                        self.assertEqual(runs[idx][metric], expected)

    def test_matching_warm_responses_do_not_mask_a_bad_cold_response(self):
        for vendor in VENDORS:
            with self.subTest(backend=vendor[1]):
                rc, report = run_qualification(vendor, REFERENCE, (b"", WARM_1, WARM_2))
                runs = self.assert_verdict(rc, report, blocked_runs=[0])
                self.assertEqual(runs[0]["gpu_pcm_error"], "empty_pcm")

    def test_identical_silence_and_missing_cpu_baseline_cannot_qualify(self):
        silence = (COLD, bytes(len(WARM_1)), WARM_2)
        for vendor in VENDORS:
            with self.subTest(backend=vendor[1], fault="silent CPU and GPU"):
                rc, report = run_qualification(vendor, silence, silence)
                runs = self.assert_verdict(rc, report, blocked_runs=[1])
                self.assertEqual(runs[1]["cpu_pcm_error"], "silent_pcm")
                self.assertEqual(runs[1]["gpu_pcm_error"], "silent_pcm")
            with self.subTest(backend=vendor[1], fault="missing CPU baseline"):
                rc, report = run_qualification(vendor, (), REFERENCE)
                runs = self.assert_verdict(rc, report, blocked_runs=[0, 1, 2])
                self.assertEqual([run["cpu_pcm_error"] for run in runs], ["missing_pcm"] * 3)


if __name__ == "__main__":
    unittest.main()
