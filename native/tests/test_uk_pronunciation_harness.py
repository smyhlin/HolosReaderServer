#!/usr/bin/env python3
"""CTest contract for uk_pronunciation_harness.py and holos_pronunciation_probe."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: test_uk_pronunciation_harness.py <probe_bin> <corpus_json>", file=sys.stderr)
        return 2
    probe_bin = Path(sys.argv[1]).resolve()
    corpus_json = Path(sys.argv[2]).resolve()
    harness = Path(__file__).resolve().parent.parent / "tools" / "uk_pronunciation_harness.py"

    with tempfile.TemporaryDirectory(prefix="holos_uk_harness_test_") as td:
        tmp = Path(td)
        cmp_dir = tmp / "compare"
        cc0_dir = tmp / "cc0_pack"

        # 1. Run compare --dry-run with real native frontend probe
        proc = subprocess.run(
            [
                sys.executable, "-B", str(harness), "compare",
                "--corpus", str(corpus_json),
                "--probe-bin", str(probe_bin),
                "--output-dir", str(cmp_dir),
                "--dry-run",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        summary = json.loads(proc.stdout)
        assert summary["status"] == "ok"
        assert summary["vote_count"] == 0
        assert summary["gemma_present_locally"] is False

        report = json.loads((cmp_dir / "comparison_report.json").read_text(encoding="utf-8"))
        fp = report["fingerprint"]
        required_cats = set(fp["common_input"]["required_categories"])
        covered_cats = set(fp["common_input"]["covered_categories"])
        assert required_cats == covered_cats, f"Missing categories: {required_cats - covered_cats}"
        assert len(fp["common_input"]["corpus_sha256"]) == 64
        assert fp["normalizer_revision"]["reader_prepared_text_mode"] == "reader-prepared-v1"
        assert fp["normalizer_revision"]["reader_preparation_revision"] == "uk-reader-stress-v3"
        assert fp["preprocessing_modes"] == ["reader-prepared-v1", "raw"]

        # Verify normalized text is recorded separately from rendered audio
        assert report["text_stage"]["case_count"] >= 35
        assert report["audio_stage"]["render_count"] == len(required_cats) * 3 * 2
        assert report["vote_count"] == 0 and report["human_votes"] == []

        # Verify native frontend IPA parity on all corpus entries with expectedIpa
        for entry in report["text_stage"]["entries"]:
            sf = entry["server_frontend"]
            if isinstance(sf, dict) and "prepared_ipa_matches_expected" in sf:
                assert sf["prepared_ipa_matches_expected"] is True, f"IPA mismatch for {entry['id']}"

        # Verify Gemma INT8 missing-asset provenance & rules coverage
        gemma = report["gemma_int8_vs_rules"]
        assert gemma["gemma_asset_present_locally"] is False
        assert gemma["missing_asset_provenance"]["candidate_id"] == "gemma-3-270m-uk-verbalizer-int8"
        assert gemma["reader_rules_already_resolved"]["active_normalization_cases_passing"] == 25

        # 2. Run cc0-pack --dry-run (synthetic WAVs, level matching, A/B randomization, 0 votes)
        proc2 = subprocess.run(
            [
                sys.executable, "-B", str(harness), "cc0-pack",
                "--output-dir", str(cc0_dir),
                "--seed", "20261202",
                "--target-rms-dbfs", "-18.0",
                "--dry-run",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        cc0_summary = json.loads(proc2.stdout)
        assert cc0_summary["status"] == "ok"
        assert cc0_summary["vote_count"] == 0
        assert cc0_summary["pair_count"] == 3

        manifest = json.loads((cc0_dir / "manifest.json").read_text(encoding="utf-8"))
        blind_key = json.loads((cc0_dir / "blind_key.json").read_text(encoding="utf-8"))
        ballot = json.loads((cc0_dir / "ballot_template.json").read_text(encoding="utf-8"))
        rubric = (cc0_dir / "RUBRIC.md").read_text(encoding="utf-8")

        assert manifest["vote_count"] == 0 and manifest["human_votes"] == []
        assert ballot["vote_count"] == 0 and ballot["human_votes"] == []
        assert "веселка" in manifest["provenance_guardrail"]
        assert "0" in rubric
        assert len(blind_key["pairs"]) == 3
        for p in manifest["pairs"]:
            for side in ("A", "B"):
                assert len(p[side]["matched_wav_sha256"]) == 64
                assert abs(p[side]["matched_rms_dbfs"] - (-18.0)) < 0.2
                assert (cc0_dir / p[side]["blind_wav"]).is_file()

        # 3. Run verify-cc0-pack against the generated pack
        proc3 = subprocess.run(
            [
                sys.executable, "-B", str(harness), "verify-cc0-pack",
                "--pack-dir", str(cc0_dir),
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        v_summary = json.loads(proc3.stdout)
        assert v_summary["status"] == "ok"
        assert v_summary["checked_wavs"] == 6
        assert v_summary["mismatches"] == 0
        assert v_summary["vote_count"] == 0
        assert v_summary["human_vote_status"] == "HUMAN_VOTE_REQUIRED"

        # 4. Run verbalize-bench on Ukrainian+English corpus (S#36)
        vb_corpus = corpus_json.parent / "verbalization-benchmark-v1.json"
        vb_dir = tmp / "verbalize_bench"
        proc4 = subprocess.run(
            [
                sys.executable, "-B", str(harness), "verbalize-bench",
                "--corpus", str(vb_corpus),
                "--probe-bin", str(probe_bin),
                "--warm-iters", "20",
                "--output-dir", str(vb_dir),
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        vb_summary = json.loads(proc4.stdout)
        assert vb_summary["status"] == "ok"
        assert vb_summary["total_cases"] == 36
        assert vb_summary["uk_total"] == 24
        assert vb_summary["uk_exact"] == 20
        assert vb_summary["clean_control_drift"] == 0
        assert vb_summary["gemma_present_locally"] is False

        vb_report = json.loads((vb_dir / "verbalization_benchmark_report.json").read_text(encoding="utf-8"))
        assert vb_report["gemma_270m_int8"]["llm_metrics_measured"] is False
        assert vb_report["gemma_270m_int8"]["fabricated_metrics"] is False
        sf = vb_report["server_deterministic_frontend"]
        assert sf["server_raw_fallback"]["digits_remaining_count"] == 0
        assert sf["server_raw_fallback"]["clean_controls_drifted"] == 0
        assert sf["server_raw_fallback"]["idempotent_count"] == 36
        assert sf["memory"]["peak_rss_bytes"] > 0
        budget_rows = {r["profile"]: r for r in vb_report["profile_registry_budget_impact"]["matrix"]}
        assert budget_rows["holos-int8 (rules-only)"]["single_gen_fit_by_budget_mb"]["1024"] is True
        assert budget_rows["holos-int8 + gemma-3-270m-int8 (est.)"]["single_gen_fit_by_budget_mb"]["1024"] is False

    print("uk_pronunciation_harness_contract: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
