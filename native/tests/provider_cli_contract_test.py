"""Contract tests for canonical backend spellings, CLI/env normalization, and feature gates."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import urllib.request


def clean_env(**overrides: str) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("HOLOS_")}
    env.update(overrides)
    return env


def run_expect_fail(exe: Path, args: list[str], expected_error: str, env_overrides: dict[str, str] | None = None) -> None:
    result = subprocess.run(
        [str(exe), *args],
        env=clean_env(**(env_overrides or {})),
        capture_output=True,
        text=True,
        timeout=5,
    )
    assert result.returncode == 2, (
        f"Expected exit code 2 for args={args} env={env_overrides}, got {result.returncode}; "
        f"stdout={result.stdout!r} stderr={result.stderr!r}"
    )
    assert expected_error in result.stderr, (
        f"Expected {expected_error!r} in stderr for args={args} env={env_overrides}, got {result.stderr!r}"
    )


def test_cli_and_env_contracts(exe: Path, ov_enabled: bool, mgx_enabled: bool) -> None:
    missing_assets = "/nonexistent/holos-assets"
    missing_ort = "/nonexistent/libonnxruntime.so"

    help_text = subprocess.check_output(
        [str(exe), "--search-store", "books", "--disable-annotation-indexing",
         "--dictionary-dir", "dict", "--timing-diagnostics", "--help"],
        env=clean_env(), text=True, timeout=5,
    )
    for option in ("--search-store path", "--disable-annotation-indexing", "--dictionary-dir path", "--timing-diagnostics"):
        assert f"[{option}]" in help_text, option
    run_expect_fail(exe, ["--dictionary-dir"], "argument_requires_value")

    # 1. Invalid backend spellings fail fast with invalid_backend regardless of model/flags.
    for bad in ("directml", "rocm", "CPU", "triton-ort-cuda", ""):
        run_expect_fail(exe, ["--backend", bad], "invalid_backend")
        run_expect_fail(exe, ["--backend", bad, "--adaptive-voices"], "invalid_backend")
        run_expect_fail(exe, ["--backend", bad], "invalid_backend", {"HOLOS_MODEL": "supertonic-3"})
        run_expect_fail(exe, [], "invalid_backend", {"HOLOS_BACKEND": bad})

    # 2. CLI --backend overrides HOLOS_BACKEND env.
    run_expect_fail(
        exe,
        ["--backend", "ort-cpu", "--assets", missing_assets, "--ort-library", missing_ort],
        "ort_runtime_load_failed",
        {"HOLOS_BACKEND": "directml"},
    )

    # 3. decoder_batch > 1 is strictly restricted to triton-cuda.
    for non_batch in ("cpu", "ort-cpu", "cuda", "ort-cuda", "openvino-gpu", "ort-openvino-gpu", "migraphx", "ort-migraphx", "triton"):
        run_expect_fail(
            exe,
            ["--backend", non_batch, "--triton-decoder-batch", "2"],
            "decoder_batch_requires_triton_cuda",
        )

    # 4. CPU alias parity for Holos prepared add-ons (adaptive voices, all-holos-voices, flashsr).
    for cpu_alias in ("cpu", "ort-cpu"):
        for extra in (["--adaptive-voices"], ["--all-holos-voices"], ["--flashsr"], ["--adaptive-voices", "--flashsr"]):
            run_expect_fail(
                exe,
                ["--backend", cpu_alias, "--assets", missing_assets, "--ort-library", missing_ort, *extra],
                "ort_runtime_load_failed",
            )
            run_expect_fail(
                exe,
                ["--assets", missing_assets, "--ort-library", missing_ort, *extra],
                "ort_runtime_load_failed",
                {"HOLOS_BACKEND": cpu_alias},
            )
        # Built-in --stress remains mutually exclusive with adaptive/flashsr on both aliases.
        run_expect_fail(exe, ["--backend", cpu_alias, "--adaptive-voices", "--stress"], "adaptive_requires_holos_without_builtin_stress")
        run_expect_fail(exe, ["--backend", cpu_alias, "--flashsr", "--stress"], "flashsr_requires_holos_without_builtin_stress")

    # 5. Legacy remote triton (CPU) continues to reject prepared add-ons.
    for flag, expected in (
        ("--adaptive-voices", "adaptive_requires_holos_without_builtin_stress"),
        ("--all-holos-voices", "adaptive_requires_holos_without_builtin_stress"),
        ("--flashsr", "flashsr_requires_holos_without_builtin_stress"),
    ):
        run_expect_fail(exe, ["--backend", "triton", flag], expected)

    # 6. Local ORT GPU providers admit prepared add-ons and preserve strict disabled/device fail-fast.
    for cuda_alias in ("cuda", "ort-cuda"):
        run_expect_fail(
            exe,
            ["--backend", cuda_alias, "--adaptive-voices", "--flashsr", "--assets", missing_assets, "--ort-library", missing_ort],
            "ort_runtime_load_failed",
        )
        run_expect_fail(exe, ["--backend", cuda_alias, "--adaptive-voices", "--stress"], "adaptive_requires_holos_without_builtin_stress")

    ov_expected = "ort_runtime_load_failed" if ov_enabled else "ort_openvino_gpu_disabled"
    for ov_alias in ("openvino-gpu", "ort-openvino-gpu"):
        run_expect_fail(
            exe,
            ["--backend", ov_alias, "--openvino-device", "GPU.0", "--adaptive-voices", "--flashsr",
             "--assets", missing_assets, "--ort-library", missing_ort],
            ov_expected,
        )
        run_expect_fail(
            exe,
            ["--backend", ov_alias, "--openvino-device", "CPU", "--adaptive-voices"],
            "invalid_ort_openvino_device",
        )
        run_expect_fail(exe, ["--backend", ov_alias, "--adaptive-voices", "--stress"], "adaptive_requires_holos_without_builtin_stress")

    mgx_expected = "ort_runtime_load_failed" if mgx_enabled else "ort_migraphx_disabled"
    for mgx_alias in ("migraphx", "ort-migraphx"):
        run_expect_fail(
            exe,
            ["--backend", mgx_alias, "--device-id", "0", "--adaptive-voices", "--flashsr",
             "--assets", missing_assets, "--ort-library", missing_ort],
            mgx_expected,
        )
        run_expect_fail(
            exe,
            ["--backend", mgx_alias, "--device-id", "-1", "--adaptive-voices"],
            "invalid_number",
        )
        run_expect_fail(exe, ["--backend", mgx_alias, "--adaptive-voices", "--stress"], "adaptive_requires_holos_without_builtin_stress")

    # 7. Supertonic 3 accepts both cpu and ort-cpu and rejects all non-CPU backends + Holos-only flags.
    for cpu_alias in ("cpu", "ort-cpu"):
        result = subprocess.run(
            [str(exe), "--backend", cpu_alias, "--assets", missing_assets, "--ort-library", missing_ort],
            env=clean_env(HOLOS_MODEL="supertonic-3"),
            capture_output=True,
            text=True,
            timeout=5,
        )
        assert result.returncode == 2, f"Expected rc=2 for supertonic {cpu_alias}, got {result.returncode}"
        assert "unsupported_supertonic_backend" not in result.stderr, (
            f"supertonic-3 must accept {cpu_alias!r}, got {result.stderr!r}"
        )
        run_expect_fail(
            exe,
            ["--backend", cpu_alias, "--adaptive-voices"],
            "adaptive_requires_holos_without_builtin_stress",
            {"HOLOS_MODEL": "supertonic-3"},
        )
        run_expect_fail(
            exe,
            ["--backend", cpu_alias, "--flashsr"],
            "flashsr_requires_holos_without_builtin_stress",
            {"HOLOS_MODEL": "supertonic-3"},
        )

    for non_cpu in ("cuda", "ort-cuda", "openvino-gpu", "ort-openvino-gpu", "migraphx", "ort-migraphx", "triton", "triton-cuda"):
        run_expect_fail(
            exe,
            ["--backend", non_cpu],
            "unsupported_supertonic_backend",
            {"HOLOS_MODEL": "supertonic-3"},
        )

    # 8. Auth guardrail for offline jobs remains intact on ort-cpu.
    run_expect_fail(exe, ["--backend", "ort-cpu"], "offline_token_required", {"HOLOS_OFFLINE": "1"})


def query_capabilities(exe: Path, assets: Path, ort_lib: Path, token_file: Path, extra_args: list[str], extra_env: dict[str, str]) -> tuple[dict, dict]:
    proc = subprocess.Popen(
        [
            str(exe),
            "--assets", str(assets),
            "--ort-library", str(ort_lib),
            "--bind", "127.0.0.1",
            "--port", "0",
            "--threads", "4",
            "--token-file", str(token_file),
            *extra_args,
        ],
        env=clean_env(HOLOS_OFFLINE="1", **extra_env),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        assert proc.stdout is not None
        ready = proc.stdout.readline().strip()
        match = re.search(r"127\.0\.0\.1:(\d+)$", ready)
        assert match, f"Server failed to start cleanly: stdout={ready!r} stderr={proc.stderr.read() if proc.stderr else ''!r}"
        port = int(match.group(1))
        token = token_file.read_text().strip()
        headers = {"Authorization": f"Bearer {token}"}
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/healthz", timeout=5) as resp:
            health = json.loads(resp.read().decode())
        req = urllib.request.Request(f"http://127.0.0.1:{port}/v1/capabilities", headers=headers)
        with urllib.request.urlopen(req, timeout=5) as resp:
            caps = json.loads(resp.read().decode())
        return health, caps
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def test_live_capabilities_parity(exe: Path, assets: Path, ort_lib: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="holos-provider-caps-") as folder:
        token_file = Path(folder) / "token"
        token_file.write_text("provider-contract-test-token-32bytes")
        token_file.chmod(0o600)

        has_flash = (assets / "flashsr.onnx").exists()
        has_adaptive = (assets / "speaker-43.f32le").exists()
        flags: list[str] = []
        if has_adaptive:
            flags.append("--adaptive-voices")
        if has_flash:
            flags.append("--flashsr")

        with ThreadPoolExecutor(max_workers=3) as pool:
            f_cpu = pool.submit(query_capabilities, exe, assets, ort_lib, token_file, ["--backend", "cpu", *flags], {})
            f_ort = pool.submit(query_capabilities, exe, assets, ort_lib, token_file, ["--backend", "ort-cpu", *flags], {})
            f_env = pool.submit(query_capabilities, exe, assets, ort_lib, token_file, flags, {"HOLOS_BACKEND": "ort-cpu"})
            h_cpu, c_cpu = f_cpu.result()
            h_ort, c_ort = f_ort.result()
            h_env, c_env = f_env.result()

        assert h_cpu == {"backend": "ort-cpu", "status": "ready"}, h_cpu
        assert h_ort == h_cpu, (h_ort, h_cpu)
        assert h_env == h_cpu, (h_env, h_cpu)
        assert c_ort == c_cpu, (c_ort, c_cpu)
        assert c_env == c_cpu, (c_env, c_cpu)
        assert c_cpu["live"]["backend"] == "ort-cpu", c_cpu
        assert c_cpu["offline"]["backend"] == "ort-cpu", c_cpu
        if has_adaptive:
            assert len(c_cpu["adaptiveVoices"]["live"]) >= 2, c_cpu["adaptiveVoices"]
            assert all(v["backend"] == "ort-cpu" for v in c_cpu["adaptiveVoices"]["live"]), c_cpu["adaptiveVoices"]
            assert all(v["backend"] == "ort-cpu" for v in c_cpu["adaptiveVoices"]["offline"]), c_cpu["adaptiveVoices"]
        if has_flash:
            assert len(c_cpu["audioAddons"]["live"]) >= 1, c_cpu["audioAddons"]
            assert all(v["backend"] == "ort-cpu" for v in c_cpu["audioAddons"]["live"]), c_cpu["audioAddons"]
            assert all(v["backend"] == "ort-cpu" for v in c_cpu["audioAddons"]["offline"]), c_cpu["audioAddons"]
            if has_adaptive:
                assert len(c_cpu["adaptiveVoices"]["audioAddons"]) >= 1, c_cpu["adaptiveVoices"]
                for entry in c_cpu["adaptiveVoices"]["audioAddons"]:
                    assert all(v["backend"] == "ort-cpu" for v in entry["live"]), entry
                    assert all(v["backend"] == "ort-cpu" for v in entry["offline"]), entry


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openvino-enabled", type=int, default=0)
    parser.add_argument("--migraphx-enabled", type=int, default=0)
    parser.add_argument("--assets", type=Path, default=None)
    parser.add_argument("--ort-library", type=Path, default=None)
    args = parser.parse_args()

    exe = args.executable.resolve()
    test_cli_and_env_contracts(exe, bool(args.openvino_enabled), bool(args.migraphx_enabled))

    assets = args.assets or (Path(os.environ["HOLOS_TEST_ASSETS"]) if os.environ.get("HOLOS_TEST_ASSETS") else None)
    ort_lib = args.ort_library or (Path(os.environ["HOLOS_TEST_ORT_LIBRARY"]) if os.environ.get("HOLOS_TEST_ORT_LIBRARY") else None)
    if assets and ort_lib and assets.exists() and ort_lib.exists():
        test_live_capabilities_parity(exe, assets, ort_lib)
        print("Provider CLI/env and live /v1/capabilities parity contract checks passed")
    else:
        print("Provider CLI/env contract checks passed")


if __name__ == "__main__":
    main()
