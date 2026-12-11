#!/usr/bin/env python3
"""Deterministic contract test for GPU qualification ORT placement profiling (#110)."""
from __future__ import annotations

import json
import sys
import tempfile
import types
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent.parent / "tools"
sys.path.insert(0, str(TOOLS_DIR))

import gpu_qualification_common as gqc  # noqa: E402


class _FakeInput:
    def __init__(self, name: str, shape: list[object], ort_type: str) -> None:
        self.name = name
        self.shape = shape
        self.type = ort_type


def _make_fake_ort(
    provider_name: str,
    *,
    fallback_stage: str | None = None,
    emit_nodes_only_after_run: bool = True,
) -> tuple[types.ModuleType, list[dict[str, object]]]:
    calls: list[dict[str, object]] = []

    class FakeSessionOptions:
        def __init__(self) -> None:
            self.enable_profiling = False
            self.profile_file_prefix = ""
            self.entries: dict[str, str] = {}

        def add_session_config_entry(self, key: str, value: str) -> None:
            self.entries[key] = value

    class FakeInferenceSession:
        def __init__(self, model_path: str, sess_options: FakeSessionOptions, providers: list[object]) -> None:
            self.model_name = Path(model_path).name
            self.sess_options = sess_options
            self.providers = providers
            self.run_count = 0
            self.profile_closed = False
            self.record = {
                "model": self.model_name,
                "run_before_end_profiling": False,
                "run_count": 0,
                "end_profiling_called": False,
            }
            calls.append(self.record)

        def get_providers(self) -> list[str]:
            return [provider_name]

        def get_inputs(self) -> list[_FakeInput]:
            return [
                _FakeInput("tokens", [1, "seq_len"], "tensor(int64)"),
                _FakeInput("token_lengths", [1], "tensor(int64)"),
                _FakeInput("speaker", [1, 256], "tensor(float)"),
            ]

        def run(self, output_names: object, input_feed: dict[str, object]) -> list[object]:
            assert not self.profile_closed, f"{self.model_name}: run() called after end_profiling()"
            assert "tokens" in input_feed and "token_lengths" in input_feed and "speaker" in input_feed
            self.run_count += 1
            self.record["run_count"] = self.run_count
            self.record["run_before_end_profiling"] = True
            return [[]]

        def end_profiling(self) -> str:
            self.profile_closed = True
            self.record["end_profiling_called"] = True
            out_path = Path(f"{self.sess_options.profile_file_prefix}_profile.json")
            events: list[dict[str, object]] = [
                {"cat": "Session", "name": "model_loading_uri", "args": {}},
                {"cat": "Session", "name": "session_initialization", "args": {}},
            ]
            if not emit_nodes_only_after_run or self.run_count > 0:
                ep = "CPUExecutionProvider" if self.model_name == fallback_stage else provider_name
                events.append({
                    "cat": "Node",
                    "name": f"{self.model_name}_matmul_0",
                    "args": {"provider": ep},
                })
            out_path.write_text(json.dumps(events), encoding="utf-8")
            return str(out_path)

    mod = types.ModuleType("onnxruntime")
    mod.__version__ = "1.20.0-fake"
    mod.get_available_providers = lambda: [provider_name, "CPUExecutionProvider"]
    mod.SessionOptions = FakeSessionOptions
    mod.InferenceSession = FakeInferenceSession
    return mod, calls


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="holos-gpu-qual-test-") as td:
        assets = Path(td)
        for stage in gqc.HOLOS_STAGE_MODELS:
            (assets / stage).write_bytes(b"fake-onnx")

        # 1. Both OpenVINO and MIGraphX must execute inference on all 4 stages before end_profiling()
        for ep, opts in (
            ("OpenVINOExecutionProvider", {"device_type": "GPU.0", "enable_dynamic_shapes": True}),
            ("MIGraphXExecutionProvider", {"device_id": 0, "migraphx_fp16_enable": False}),
        ):
            fake_ort, calls = _make_fake_ort(ep)
            prev = sys.modules.get("onnxruntime")
            sys.modules["onnxruntime"] = fake_ort
            try:
                result = gqc.probe_ort_graph_placement(assets, ep, opts)
            finally:
                if prev is None:
                    sys.modules.pop("onnxruntime", None)
                else:
                    sys.modules["onnxruntime"] = prev

            assert result["available"] is True, f"{ep}: expected available"
            assert len(calls) == 4, f"{ep}: expected 4 sessions, got {len(calls)}"
            for rec in calls:
                assert rec["run_count"] == 1, f"{ep}: {rec['model']} did not run inference"
                assert rec["run_before_end_profiling"] is True, f"{ep}: {rec['model']} ran after end_profiling"
                assert rec["end_profiling_called"] is True, f"{ep}: {rec['model']} did not close profile"

            gate = gqc.evaluate_stage_placement_gate(result)
            assert gate["all_stages_placed"] is True, f"{ep}: expected gate pass, got {gate}"

        # 2. Trace ended before inference (init-only, 0 Node events) MUST fail
        init_only_path = assets / "init_only_profile.json"
        init_only_path.write_text(json.dumps([
            {"cat": "Session", "name": "model_loading_uri", "args": {}},
            {"cat": "Session", "name": "session_initialization", "args": {}},
        ]), encoding="utf-8")
        init_trace = gqc.parse_ort_profile_trace(init_only_path, "OpenVINOExecutionProvider")
        assert init_trace["inference_trace_present"] is False
        assert init_trace["total_node_events"] == 0
        assert init_trace["placement_proven"] is False

        unexecuted_gate = gqc.evaluate_stage_placement_gate({
            "stages": {
                stage: {
                    "session_created": True,
                    "inference_executed": False,
                    "profile_trace": init_trace,
                }
                for stage in gqc.HOLOS_STAGE_MODELS
            }
        })
        assert unexecuted_gate["all_stages_placed"] is False
        assert set(unexecuted_gate["unexecuted_stages"]) == set(gqc.HOLOS_STAGE_MODELS)

        # 3. Missing-stage control: 3 of 4 stages present MUST fail
        partial_assets = Path(td) / "partial"
        partial_assets.mkdir()
        for stage in gqc.HOLOS_STAGE_MODELS[:3]:
            (partial_assets / stage).write_bytes(b"fake-onnx")
        fake_ort, _ = _make_fake_ort("OpenVINOExecutionProvider")
        sys.modules["onnxruntime"] = fake_ort
        try:
            partial_res = gqc.probe_ort_graph_placement(partial_assets, "OpenVINOExecutionProvider", {"device_type": "GPU.0"})
        finally:
            sys.modules.pop("onnxruntime", None)
        partial_gate = gqc.evaluate_stage_placement_gate(partial_res)
        assert partial_gate["all_stages_placed"] is False
        assert "decoder_window.onnx" in partial_gate["unexecuted_stages"]

        # Also fail if a stage key is omitted from stages dict completely
        omitted_stages = {k: v for k, v in partial_res["stages"].items() if k != "decoder_window.onnx"}
        omitted_gate = gqc.evaluate_stage_placement_gate({"stages": omitted_stages})
        assert omitted_gate["all_stages_placed"] is False
        assert omitted_gate["missing_stages"] == ["decoder_window.onnx"]

        # 4. CPU-fallback control: one stage falling back to CPUExecutionProvider MUST fail
        fake_ort_fb, _ = _make_fake_ort("MIGraphXExecutionProvider", fallback_stage="prosody.onnx")
        sys.modules["onnxruntime"] = fake_ort_fb
        try:
            fb_res = gqc.probe_ort_graph_placement(assets, "MIGraphXExecutionProvider", {"device_id": 0})
        finally:
            sys.modules.pop("onnxruntime", None)
        fb_gate = gqc.evaluate_stage_placement_gate(fb_res)
        assert fb_gate["all_stages_placed"] is False
        assert fb_gate["cpu_fallback_stages"] == ["prosody.onnx"]
        assert "prosody.onnx" in fb_gate["unproven_stages"]

    print("gpu_qualification_placement_contract: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
