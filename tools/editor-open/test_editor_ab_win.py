"""Synthetic controls for the HWND receipt, paired floor and comparison."""
import copy
import io
import json
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest
from contextlib import redirect_stdout
from decimal import Decimal
from pathlib import Path
from subprocess import CompletedProcess
from unittest.mock import Mock, patch

import editor_ab
import editor_ab_win as win
from fixture.test_probe_fixture_win import check_planted_backend


def observation(**defects):
    geometry = {
        "width": 320, "height": 200, "dpi": 96,
        "path_receipt": {"backend": "gdi", "render_path": "cpu-raster", "adapter_name": "none",
                         "adapter_class": "none", "path_changed": False},
    }
    close = 1 + defects.get("close_ms", 0)
    event = 1 + defects.get("main_ms_per_event", 0)
    return {
        "schema_version": 2, "platform": "win32", "architecture": "x64", "format": "clap",
        "clap_id": "org.pulp.editor-ab-fixture-win",
        "editor_first_content_ms": 10 + defects.get("editor_open_to_content_ms", 0),
        "first_content_via": "org.pulp.editor-ab-content/1",
        "max_rss_bytes": (32 + defects.get("max_rss_mb", 0)) * 1048576,
        **copy.deepcopy(geometry),
        "steps": [{"name": "mouse_move", "events": 32, "event_ms_total": 32 * event,
                   "event_ms": [event] * 32},
                  {"name": "editor_close", "close_ms": close},
                  {"name": "final_close", "close_ms": close}],
        "reopens": [{"ok": True, "first_content_ms": 10 + defects.get("reopen_to_content_ms", 0),
                     "first_content_via": "org.pulp.editor-ab-content/1",
                     **copy.deepcopy(geometry)}],
    }


def saved_runs(candidate=None):
    return {"blocks": [
        {"a": observation(), "aa": observation(), "b": observation(**(candidate or {})),
         "calibration_before_ms": 100, "calibration_after_ms": 101,
         "controls": {metric: observation(**{metric: delta * 2})
                      for metric, delta in win.THRESHOLDS.items()}}
        for _ in range(10)
    ]}


def set_total(run, total):
    run["steps"][0].update(event_ms_total=total, event_ms=[total / 32] * 32)


class WindowsJudgeTest(unittest.TestCase):
    def test_a_a_with_sensitive_controls(self):
        report, code = win.evaluate(saved_runs())
        self.assertEqual(code, 0)
        self.assertEqual(set(report["metrics"]), set(win.THRESHOLDS))
        for row in report["metrics"].values():
            for sample in row.get("phases", {"metric": row}).values():
                self.assertEqual((sample["control_hits"], sample["aa_offset"]), (10, 0))
        self.assertIn("GPU memory", report["unmeasured"])

    def test_constant_baseline_bias_is_insensitive(self):
        metric = "editor_open_to_content_ms"
        for a, aa in ((10, 19), (19, 10)):
            with self.subTest(a=a, aa=aa):
                saved = saved_runs({metric: 8})
                for block in saved["blocks"]:
                    block["a"] = observation(**{metric: a - 10})
                    block["aa"] = observation(**{metric: aa - 10})
                    block["controls"][metric] = observation(**{metric: 17})

                report, code = win.evaluate(saved)
                row = report["metrics"][metric]
                self.assertEqual((report["verdict"], code), ("INSENSITIVE", 3))
                self.assertEqual(row["verdict"], "INSENSITIVE")
                self.assertEqual(row["aa_offset"], aa - a)
                self.assertEqual(row["aa_iqr"], 0)
                self.assertEqual(row["paired_deltas"], [-1] * 10)
                self.assertEqual(row["control_hits"], 10)

    def test_baseline_bias_budget_boundary(self):
        metric = "editor_open_to_content_ms"
        for offset, verdict in ((-8.25, "INSENSITIVE"), (-8, "pass"),
                                (8, "pass"), (8.25, "INSENSITIVE")):
            with self.subTest(offset=offset):
                saved = saved_runs()
                for block in saved["blocks"]:
                    block["aa"] = observation(**{metric: offset})
                    block["controls"][metric] = observation(**{metric: 20})

                report, _ = win.evaluate(saved)
                row = report["metrics"][metric]
                self.assertEqual(row["verdict"], verdict)
                self.assertEqual(row["aa_offset"], offset)
                self.assertEqual(row["control_hits"], 10)

    def test_fractional_event_bias_budget_boundary(self):
        metric = "main_ms_per_event"
        for total, offset, verdict, code in ((28.7999, 0.199996875, "smoke pass", 0),
                                             (28.8, 0.2, "smoke pass", 0),
                                             (28.8001, 0.200003125, "INSENSITIVE", 3)):
            for a, aa, sign in ((22.4, total, 1), (total, 22.4, -1)):
                with self.subTest(a=a, aa=aa):
                    saved = saved_runs()
                    for block in saved["blocks"]:
                        for arm, timing in (("a", a), ("aa", aa), ("b", a)):
                            set_total(block[arm], timing)

                    report, actual_code = self.evaluate_saved(saved)
                    row = report["metrics"][metric]
                    self.assertEqual(row["aa_offset"], sign * offset)
                    self.assertEqual(row["aa_iqr"], 0)
                    self.assertEqual((row["control_hits"], row["control_count"]), (10, 10))
                    self.assertEqual((report["verdict"], actual_code), (verdict, code))

    def test_event_candidate_at_saved_tick_boundaries(self):
        for total, verdict, code in ((38.3999, "smoke pass", 0), (38.4, "FAIL", 1), (38.4001, "FAIL", 1)):
            with self.subTest(total=total):
                saved = saved_runs()
                for block in saved["blocks"]:
                    set_total(block["b"], total)
                report, actual_code = self.evaluate_saved(saved)
                self.assertEqual((report["verdict"], actual_code), (verdict, code))

    def test_event_control_at_saved_tick_boundaries(self):
        metric = "main_ms_per_event"
        for total, reaches_limit in ((38.3999, False), (38.4, True), (38.4001, True)):
            with self.subTest(total=total):
                saved = saved_runs()
                for block in saved["blocks"]:
                    set_total(block["controls"][metric], total)
                report, code = self.evaluate_saved(saved)
                self.assertEqual(report["metrics"][metric]["control_hits"], 10 if reaches_limit else 0)
                self.assertEqual((report["verdict"], code),
                                 ("smoke pass", 0) if reaches_limit else ("INSENSITIVE", 3))

    def test_event_iqr_at_saved_tick_boundaries(self):
        metric = "main_ms_per_event"
        for total, iqr, verdict in ((28.7999, 0.199996875, "smoke pass"),
                                     (28.8, 0.2, "smoke pass"),
                                     (28.8001, 0.200003125, "INSENSITIVE")):
            with self.subTest(total=total):
                saved = saved_runs()
                for i, block in enumerate(saved["blocks"]):
                    set_total(block["a"], 22.4)
                    set_total(block["b"], 22.4)
                    set_total(block["aa"], 22.4 if i < 5 else total)
                report, code = self.evaluate_saved(saved)
                self.assertEqual((report["verdict"], code), (verdict, 0 if iqr <= 0.2 else 3))
                self.assertEqual(report["metrics"][metric]["aa_iqr"], iqr)

    def test_large_replay_signed_budget_rejects_one_extra_tick(self):
        metric = "main_ms_per_event"
        for total, verdict, code in ((10_999_999_999.9999, "smoke pass", 0),
                                     (11_000_000_000, "smoke pass", 0),
                                     (11_000_000_000.0001, "INSENSITIVE", 3)):
            with self.subTest(total=total):
                saved = saved_runs()
                for block in saved["blocks"]:
                    for arm, timing in (("a", 10_000_000_000), ("aa", total), ("b", 10_000_000_000)):
                        set_total(block[arm], timing)
                    set_total(block["controls"][metric], 20_000_000_000)
                report, actual_code = self.evaluate_saved(saved)
                self.assertEqual((report["verdict"], actual_code), (verdict, code))
                self.assertEqual(report["metrics"][metric]["threshold"], 31_250_000)

    def test_dynamic_limit_uses_the_saved_decimal_lexeme(self):
        metric = "main_ms_per_event"
        saved = saved_runs()
        for block in saved["blocks"]:
            for arm, total in (("a", 96), ("aa", 96), ("b", 105.6)):
                set_total(block[arm], total)
            set_total(block["controls"][metric], 128)
        payload = json.dumps(saved)
        for total, verdict, code in (("105.599999999999999999", "smoke pass", 0),
                                     ("105.6", "FAIL", 1),
                                     ("105.600000000000000001", "FAIL", 1)):
            with self.subTest(total=total):
                report, actual_code = self.evaluate_payload(payload.replace("105.6", total))
                self.assertEqual((report["verdict"], actual_code), (verdict, code))
                self.assertEqual(report["metrics"][metric]["threshold"], 0.3)

    def test_collector_preserves_exact_candidate_when_saved_and_replayed(self):
        metric = "main_ms_per_event"
        lexeme = "105.599999999999999999"
        runs = {f"{name}.clap": observation(**{name: threshold * 2})
                for name, threshold in win.THRESHOLDS.items()}
        runs.update({"a.clap": observation(), "b.clap": observation()})
        for name, total in (("a.clap", 96), ("b.clap", 105.6), (f"{metric}.clap", 128)):
            set_total(runs[name], total)
        payloads = {name: json.dumps(run) for name, run in runs.items()}
        payloads["b.clap"] = payloads["b.clap"].replace("105.6", lexeme)

        def run(argv, **kwargs):
            Path(argv[6]).write_text(payloads[Path(argv[4]).name], encoding="utf-8")
            return CompletedProcess(argv, 0)

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            probe = root / "probe.exe"
            out = root / "runs.json"
            for path in (probe, *(root / name for name in runs)):
                path.write_bytes(path.name.encode())
            args = ["win32", "--probe", str(probe), "--a", str(root / "a.clap"),
                    "--b", str(root / "b.clap"), "--out", str(out)]
            for name in win.THRESHOLDS:
                control = root / f"{name}.clap"
                args.extend(("--control", f"{name}={control}"))

            collected = io.StringIO()
            collect = win.collect

            def collect_with_fixed_calibration(*args):
                return collect(*args, calibrate=lambda: 10)

            with (patch.object(win.subprocess, "run", side_effect=run),
                  patch.object(win, "collect", side_effect=collect_with_fixed_calibration),
                  redirect_stdout(collected)):
                self.assertEqual(editor_ab.main(args), 0)

            payload = out.read_text(encoding="utf-8")
            replay, code = self.evaluate_payload(payload)
            self.assertEqual((replay["verdict"], code), ("smoke pass", 0))
            self.assertEqual(replay, json.loads(collected.getvalue()))
            saved = json.loads(payload, parse_float=Decimal)
            self.assertEqual(saved["blocks"][0]["b"]["steps"][0]["event_ms_total"], Decimal(lexeme))
            ordinary = json.loads(payload)
            self.assertEqual(ordinary["blocks"][0]["b"]["clap_id"], "org.pulp.editor-ab-fixture-win")
            self.assertEqual(set(ordinary), {"blocks", "host", "sha256"})

    def test_drift_budget_is_inclusive_at_exact_five_percent(self):
        saved = saved_runs()
        for after, quiet, verdict, code in (("10.55145", 10, "smoke pass", 0),
                                            ("10.551450000000000001", 0, "NOISY", 3)):
            with self.subTest(after=after):
                for block in saved["blocks"]:
                    block.update(calibration_before_ms=10.049, calibration_after_ms=10.55145)
                payload = json.dumps(saved).replace("10.55145", after)
                report, actual_code = self.evaluate_payload(payload)
                self.assertEqual((report["quiet_blocks"], report["verdict"], actual_code),
                                 (quiet, verdict, code))

    def test_finite_replay_scores_even_when_regression_limit_overflows_float(self):
        metric = "editor_open_to_content_ms"
        for spread, limit in ((8e307, 1.6e308), (1.7e308, None)):
            with self.subTest(spread=spread):
                saved = saved_runs()
                for index, block in enumerate(saved["blocks"]):
                    block["aa"]["editor_first_content_ms"] = spread if index >= 5 else 10
                report, code = self.evaluate_saved(saved)
                self.assertEqual((report["verdict"], code), ("INSENSITIVE", 3))
                row = report["metrics"][metric]
                self.assertEqual(row["aa_iqr"], spread)
                self.assertEqual(row["regression_limit"], limit)
                self.assertEqual(row["baseline"], 10)

    def test_each_injected_candidate_defect_fails_only_its_metric(self):
        for metric, threshold in win.THRESHOLDS.items():
            with self.subTest(metric=metric):
                report, code = win.evaluate(saved_runs({metric: threshold * 2}))
                self.assertEqual(code, 1)
                self.assertEqual([k for k, v in report["metrics"].items() if v["verdict"] == "FAIL"],
                                 [metric])

    def test_one_clean_pair_cannot_hide_a_regression(self):
        for metric, threshold in win.THRESHOLDS.items():
            with self.subTest(metric=metric):
                saved = saved_runs({metric: threshold * 2})
                saved["blocks"][0]["b"] = observation()
                report, code = win.evaluate(saved)
                self.assertEqual(code, 1)
                self.assertEqual(report["metrics"][metric]["verdict"], "FAIL")

    def test_pair_at_threshold_fails(self):
        saved = saved_runs()
        saved["blocks"][0]["b"] = observation(close_ms=win.THRESHOLDS["close_ms"])
        report, code = win.evaluate(saved)
        self.assertEqual(code, 1)
        self.assertEqual(report["metrics"]["close_ms"]["verdict"], "FAIL")

    def test_close_regression_is_scored_per_close(self):
        for index, step in enumerate(("editor_close", "final_close"), start=1):
            for delta, verdict, code in ((Decimal("4.999999999999999999"), "pass", 0),
                                         (5, "FAIL", 1), (8, "FAIL", 1)):
                with self.subTest(step=step, delta=delta):
                    saved = saved_runs()
                    for block in saved["blocks"]:
                        block["b"]["steps"][index]["close_ms"] += delta
                    report, actual = win.evaluate(saved)
                    close = report["metrics"]["close_ms"]
                    self.assertEqual((close["verdict"], actual), (verdict, code))
                    self.assertEqual(close["phases"][step]["verdict"], verdict)
                    self.assertEqual(close["phases"][step]["regression_limit"], 5)
                    other = saved["blocks"][0]["b"]["steps"][3 - index]["name"]
                    self.assertEqual(close["phases"][other]["paired_deltas"], [0] * 10)

    def test_one_slow_close_fails_a_retained_block(self):
        for index in (1, 2):
            with self.subTest(index=index):
                saved = saved_runs()
                saved["blocks"][0]["b"]["steps"][index]["close_ms"] += 8
                report, code = win.evaluate(saved)
                self.assertEqual((report["metrics"]["close_ms"]["verdict"], code), ("FAIL", 1))

    def test_each_close_needs_a_sensitive_control(self):
        for index, step in enumerate(("editor_close", "final_close"), start=1):
            for other_delta, verdict, code in ((0, "INSENSITIVE", 3), (8, "FAIL", 1)):
                with self.subTest(step=step, other_delta=other_delta):
                    saved = saved_runs()
                    for block in saved["blocks"]:
                        block["controls"]["close_ms"]["steps"][index]["close_ms"] = 1
                        block["b"]["steps"][3 - index]["close_ms"] += other_delta
                    report, actual = win.evaluate(saved)
                    close = report["metrics"]["close_ms"]
                    self.assertEqual((close["verdict"], actual), (verdict, code))
                    self.assertEqual(close["phases"][step]["control_hits"], 0)
                    self.assertEqual(close["phases"][step]["verdict"], "INSENSITIVE")

    def test_close_reference_budgets_are_exact_and_independent(self):
        tick = Decimal("0.000000000000000001")
        for sample, bound in (("bias", Decimal(5)), ("iqr", Decimal(5))):
            for extra in (0, tick):
                with self.subTest(sample=sample, extra=extra):
                    saved = saved_runs()
                    for index, block in enumerate(saved["blocks"]):
                        offset = bound + extra if sample == "bias" or index >= 5 else 0
                        for arm, value in (("a", 10), ("aa", 10 + offset), ("b", 10)):
                            block[arm]["steps"][1]["close_ms"] = value
                        block["controls"]["close_ms"]["steps"][1]["close_ms"] = 40
                    report, code = win.evaluate(saved)
                    close = report["metrics"]["close_ms"]
                    self.assertEqual((close["verdict"], code),
                                     ("INSENSITIVE", 3) if extra else ("pass", 0))
                    self.assertEqual(close["phases"]["final_close"]["verdict"], "pass")

    def test_undetectable_control_is_insensitive(self):
        for metric in win.THRESHOLDS:
            with self.subTest(metric=metric):
                saved = saved_runs()
                for i, block in enumerate(saved["blocks"]):
                    if i < 2:
                        block["controls"][metric] = observation()
                report, code = win.evaluate(saved)
                self.assertEqual(code, 3)
                self.assertEqual(report["metrics"][metric]["verdict"], "INSENSITIVE")

    def test_missing_controls_count_as_misses_in_retained_blocks(self):
        for metric in ("editor_open_to_content_ms", "close_ms"):
            saved = saved_runs()
            saved["blocks"].extend(copy.deepcopy(saved["blocks"][:2]))
            for missing, verdict, code in ((1, "smoke pass", 0), (2, "INSENSITIVE", 3)):
                with self.subTest(metric=metric, missing=missing):
                    saved["blocks"][-missing]["controls"].pop(metric)
                    report, actual_code = win.evaluate(saved)
                    row = report["metrics"][metric]
                    self.assertEqual((report["verdict"], actual_code), (verdict, code))
                    samples = row["phases"].values() if metric == "close_ms" else (row,)
                    for sample in samples:
                        self.assertEqual((sample["control_hits"], sample["control_count"]),
                                         (12 - missing, 12))

    def test_path_mismatch_and_missing_content_refuse(self):
        for key, value in [("backend", "other"), ("path_changed", True)]:
            with self.subTest(field=key):
                saved = saved_runs()
                saved["blocks"][0]["b"]["path_receipt"][key] = value
                with self.assertRaisesRegex(ValueError, "path"):
                    win.evaluate(saved)
        saved = saved_runs()
        saved["blocks"][0]["b"]["architecture"] = "arm64"
        with self.assertRaisesRegex(ValueError, "different.*architectures"):
            win.evaluate(saved)
        saved = saved_runs()
        saved["blocks"][0]["b"]["reopens"][0]["first_content_ms"] = -1
        with self.assertRaisesRegex(ValueError, "reopen did not report content"):
            win.evaluate(saved)

    def test_same_clap_id_passes_and_is_reported(self):
        report, code = self.evaluate_saved(saved_runs())
        self.assertEqual((report["verdict"], code), ("smoke pass", 0))
        self.assertEqual(report.get("path_receipt", {}).get("clap_id"), "org.pulp.editor-ab-fixture-win")

    def test_clap_id_must_match_in_all_arms_and_controls(self):
        for arm in ("a", "aa", "b", "control"):
            for clap_id in (None, "", " ", "org.pulp.other-editor"):
                with self.subTest(arm=arm, clap_id=clap_id):
                    saved = saved_runs()
                    block = saved["blocks"][0]
                    run = block["controls"]["close_ms"] if arm == "control" else block[arm]
                    if clap_id is None:
                        del run["clap_id"]
                    else:
                        run["clap_id"] = clap_id
                    report, code = self.evaluate_saved(saved)
                    self.assertEqual((report["verdict"], code), ("REFUSED", 2))
                    self.assertIn("CLAP descriptor ID", report["reason"])

    def test_every_retained_run_requires_clap_format(self):
        for arm in ("a", "aa", "b", "control"):
            for format_name in (None, "", "vst3"):
                with self.subTest(arm=arm, format_name=format_name):
                    saved = saved_runs()
                    block = saved["blocks"][0]
                    run = block["controls"]["close_ms"] if arm == "control" else block[arm]
                    if format_name is None:
                        del run["format"]
                    else:
                        run["format"] = format_name
                    report, code = self.evaluate_saved(saved)
                    self.assertEqual((report["verdict"], code), ("REFUSED", 2))
                    self.assertIn("format must be clap", report["reason"])
                    block["calibration_after_ms"] = 110
                    saved["blocks"].append(saved_runs()["blocks"][0])
                    self.assertEqual(self.evaluate_saved(saved)[1], 0)

    def test_warp_evidence_is_scoped_to_fallback(self):
        saved = saved_runs()
        for block in saved["blocks"]:
            for run in (block["a"], block["aa"], block["b"], *block["controls"].values()):
                for obs in (run, *run["reopens"]):
                    obs["path_receipt"].update(
                        backend="d3d12", render_path="gpu", adapter_name="WARP", adapter_class="warp",
                    )
        report, code = win.evaluate(saved)
        self.assertEqual(code, 0)
        self.assertEqual(report["scope"], "fallback path measured")
        saved["blocks"][1]["b"]["reopens"][0]["path_receipt"]["adapter_class"] = "hardware"
        with self.assertRaisesRegex(ValueError, "changed on reopen"):
            win.evaluate(saved)

    def test_noise_and_paired_iqr(self):
        saved = saved_runs()
        for block in saved["blocks"][:4]:
            block["calibration_after_ms"] = 110
        self.assertEqual(win.evaluate(saved)[0]["verdict"], "NOISY")
        saved = saved_runs()
        for index, block in enumerate(saved["blocks"]):
            block["aa"]["editor_first_content_ms"] += index * 10
        report, code = win.evaluate(saved)
        self.assertEqual(code, 3)
        self.assertGreater(report["metrics"]["editor_open_to_content_ms"]["aa_iqr"], 8)

    def test_drifted_blocks_do_not_contribute_receipts(self):
        for backend in (None, "other-gdi"):
            with self.subTest(backend=backend):
                saved = saved_runs()
                block = saved_runs()["blocks"][0]
                for obs in (block["b"], *block["b"]["reopens"]):
                    obs["path_receipt"]["backend"] = backend
                block["calibration_after_ms"] = 110
                saved["blocks"].append(block)

                report, code = win.evaluate(saved)
                self.assertEqual(code, 0)
                self.assertEqual(report["quiet_blocks"], 10)
                self.assertEqual(report["path_receipt"]["backend"], "gdi")

    def test_all_drifted_blocks_are_noisy_without_a_renderer(self):
        saved = saved_runs()
        for block in saved["blocks"]:
            block["calibration_after_ms"] = 110
        report, code = win.evaluate(saved)
        self.assertEqual(code, 3)
        self.assertEqual(report["verdict"], "NOISY")
        self.assertNotIn("path_receipt", report)

    def test_fixture_requires_the_planted_backend(self):
        base = observation()
        planted = observation()
        for obs in (planted, *planted["reopens"]):
            obs["path_receipt"]["backend"] = "fixture-other-gdi"
        check_planted_backend(base, planted)
        with self.assertRaises(AssertionError):
            check_planted_backend(base, base)

    def test_incomplete_interaction_is_refused(self):
        saved = saved_runs()
        saved["blocks"][0]["b"]["steps"][0]["event_ms"].pop()
        with self.assertRaisesRegex(ValueError, "invalid HWND event timings"):
            win.evaluate(saved)

    def evaluate_saved(self, saved):
        return self.evaluate_payload(json.dumps(saved))

    def evaluate_payload(self, payload):
        with tempfile.TemporaryDirectory() as directory, redirect_stdout(io.StringIO()) as output:
            path = Path(directory, "runs.json")
            path.write_text(payload, encoding="utf-8")
            code = editor_ab.main(["win32", "--evaluate", str(path)])
            return json.loads(output.getvalue()), code

    def test_saved_content_requires_probe_provenance_on_both_opens(self):
        report, code = self.evaluate_saved(saved_runs())
        self.assertEqual((report["verdict"], code), ("smoke pass", 0))
        for stage in ("initial open", "reopen"):
            for via in ("host-attach", None):
                with self.subTest(stage=stage, via=via):
                    saved = saved_runs()
                    run = saved["blocks"][0]["b"]
                    obs = run if stage == "initial open" else run["reopens"][0]
                    if via is None:
                        del obs["first_content_via"]
                    else:
                        obs["first_content_via"] = via
                    report, code = self.evaluate_saved(saved)
                    self.assertEqual((report["verdict"], code), ("REFUSED", 2))
                    self.assertIn(f"{stage} first-content provenance", report["reason"])

    def test_extra_input_record_cannot_dilute_saved_regression(self):
        saved = saved_runs({"main_ms_per_event": 0.4})
        report, code = self.evaluate_saved(saved)
        self.assertEqual(code, 1)
        self.assertEqual(report["metrics"]["main_ms_per_event"]["baseline"], 1.0)
        self.assertEqual(report["metrics"]["main_ms_per_event"]["control_hits"], 10)
        for block in saved["blocks"]:
            block["b"]["steps"].append(
                {"name": "extra", "events": 32, "event_ms_total": 0}
            )
        self.assertEqual(self.evaluate_saved(saved), (report, code))

    def test_unrepresentable_saved_timing_is_refused(self):
        saved = saved_runs()
        saved["blocks"][0]["b"]["steps"][0]["event_ms"][0] = 10**400
        report, code = self.evaluate_saved(saved)
        self.assertEqual(code, 2)
        self.assertEqual(report["verdict"], "REFUSED")

    def test_collection_refuses_output_aliases_before_touching_inputs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            probe, a, b, control = (root / name for name in ("probe.exe", "a.clap", "b.clap", "slow.clap"))
            originals = {path: path.name.encode() for path in (probe, a, b, control)}
            for path, contents in originals.items():
                path.write_bytes(contents)
            args = ["win32", "--probe", str(probe), "--a", str(a), "--b", str(b),
                    "--control", f"close_ms={control}", "--out"]
            aliases = [*originals, root / ".." / root.name / a.name]
            for method in ("symlink_to", "hardlink_to"):
                alias = root / method
                try:
                    getattr(alias, method)(control)
                except (NotImplementedError, OSError):
                    continue
                aliases.append(alias)
            for alias in aliases:
                with self.subTest(alias=alias.name), redirect_stdout(io.StringIO()) as output:
                    with patch.object(win, "collect", return_value=saved_runs()) as collect:
                        code = editor_ab.main([*args, str(alias)])
                    for path, contents in originals.items():
                        self.assertTrue(path.read_bytes() == contents, f"input changed: {path.name}")
                    collect.assert_not_called()
                    self.assertEqual(code, 2)
                    self.assertIn("output aliases an input", json.loads(output.getvalue())["reason"])

            standalone = root / "standalone.json"
            saved = saved_runs()
            with patch.object(win, "collect", return_value=saved) as collect, redirect_stdout(io.StringIO()):
                self.assertEqual(editor_ab.main([*args, str(standalone)]), 0)
            collect.assert_called_once()
            self.assertEqual(json.loads(standalone.read_text(encoding="utf-8")), saved)

    def test_publish_replaces_output_link_without_truncating_input(self):
        for method in ("symlink_to", "hardlink_to"):
            with self.subTest(method=method), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                probe, a, b, output = (root / name for name in ("probe.exe", "a.clap", "b.clap", "runs.json"))
                originals = {path: path.name.encode() for path in (probe, a, b)}
                for path, contents in originals.items():
                    path.write_bytes(contents)
                try:
                    getattr(output, method)(b)
                except (NotImplementedError, OSError) as exc:
                    self.skipTest(f"{method} unavailable: {exc}")
                output.unlink()
                args = ["win32", "--probe", str(probe), "--a", str(a), "--b", str(b), "--out", str(output)]
                check = win.check_output
                checks = 0

                def swap_after_check(destination, inputs):
                    nonlocal checks
                    check(destination, inputs)
                    checks += 1
                    if checks == 3:
                        getattr(destination, method)(b)

                saved = saved_runs()
                with patch.object(win, "collect", return_value=saved), redirect_stdout(io.StringIO()):
                    with patch.object(win, "check_output", side_effect=swap_after_check):
                        code = editor_ab.main(args)
                    self.assertEqual(checks, 3)
                    for path, contents in originals.items():
                        self.assertEqual(path.read_bytes(), contents)
                    if code == 2 and os.name == "nt" and method == "hardlink_to":
                        self.assertTrue(output.samefile(b))
                        output.unlink()
                    else:
                        self.assertEqual(code, 0)
                        self.assertFalse(output.samefile(b))
                        self.assertEqual(json.loads(output.read_text(encoding="utf-8")), saved)
                    saved["host"] = {"system": "second collection"}
                    self.assertEqual(editor_ab.main(args), 0)
                self.assertEqual(json.loads(output.read_text(encoding="utf-8")), saved)
                self.assertEqual(set(root.iterdir()), {*originals, output})

    def test_publish_refuses_directory_redirect_at_temporary_creation(self):
        for redirect in ("symlink", "move"):
            with (self.subTest(redirect=redirect), tempfile.TemporaryDirectory() as directory,
                  redirect_stdout(io.StringIO()) as report):
                root = Path(directory).resolve()
                measured = root / "measured"
                measured.mkdir()
                destination = root / "output"
                destination.mkdir()
                probe, a, control = (root / name for name in ("probe.exe", "a.clap", "slow.clap"))
                b = measured / "b.clap"
                originals = {path: path.name.encode() for path in (probe, a, b, control)}
                for path, contents in originals.items():
                    path.write_bytes(contents)
                output = destination / b.name
                temporary_file = tempfile.NamedTemporaryFile

                def redirect_then_create(**kwargs):
                    destination.rmdir()
                    if redirect == "move":
                        measured.rename(destination)
                    else:
                        destination.symlink_to(measured, target_is_directory=True)
                    return temporary_file(**kwargs)

                if redirect == "symlink":
                    trial = root / "trial"
                    try:
                        trial.symlink_to(measured, target_is_directory=True)
                    except (NotImplementedError, OSError) as exc:
                        self.skipTest(f"directory symlink unavailable: {exc}")
                    trial.unlink()
                args = ["win32", "--probe", str(probe), "--a", str(a), "--b", str(b),
                        "--control", f"close_ms={control}", "--out", str(output)]
                with (patch.object(win, "collect", return_value=saved_runs()),
                      patch.object(win.tempfile, "NamedTemporaryFile", side_effect=redirect_then_create)
                      as create):
                    self.assertEqual(editor_ab.main(args), 2)
                create.assert_called_once()
                reason = json.loads(report.getvalue())["reason"]
                if redirect == "move" and os.name == "nt" and b.exists():
                    self.assertEqual(b.read_bytes(), originals[b])
                    self.assertFalse(output.exists())
                    self.assertFalse(destination.exists())
                    continue
                if redirect == "move" and os.name == "nt":
                    self.assertIn(str(b), reason)
                else:
                    self.assertIn("output aliases an input", reason)
                self.assertEqual(output.read_bytes(), originals[b])
                self.assertEqual(set(destination.iterdir()), {output})
                for path in (probe, a, control):
                    self.assertEqual(path.read_bytes(), originals[path])
                if redirect == "move":
                    self.assertFalse(b.exists())
                else:
                    self.assertEqual(b.read_bytes(), originals[b])

    def test_publish_refuses_rebuilt_input_at_temporary_creation(self):
        for redirect in (False, True):
            with (self.subTest(redirect=redirect), tempfile.TemporaryDirectory() as directory,
                  redirect_stdout(io.StringIO()) as report):
                root = Path(directory).resolve()
                measured = root / "measured"
                measured.mkdir()
                destination = root / "output"
                destination.mkdir()
                probe, a, b = root / "probe.exe", root / "a.clap", measured / "b.clap"
                for path in (probe, a, b):
                    path.write_bytes(path.name.encode())
                rebuilt = measured / "rebuilt.clap"
                rebuilt.write_bytes(b"rebuilt input")
                original = b.stat()
                if redirect:
                    link = root / "redirect"
                    try:
                        link.symlink_to(measured, target_is_directory=True)
                    except (NotImplementedError, OSError) as exc:
                        self.skipTest(f"directory symlink unavailable: {exc}")
                temporary_file = tempfile.NamedTemporaryFile

                def rebuild_then_create(**kwargs):
                    if os.name == "nt":
                        with self.assertRaises(OSError):
                            rebuilt.replace(b)
                        raise OSError("input replacement denied")
                    rebuilt.replace(b)
                    self.assertFalse(os.path.samestat(b.stat(), original))
                    if redirect:
                        destination.rmdir()
                        link.rename(destination)
                    return temporary_file(**kwargs)

                output = destination / b.name
                args = ["win32", "--probe", str(probe), "--a", str(a), "--b", str(b),
                        "--out", str(output)]
                with (patch.object(win, "collect", return_value=saved_runs()),
                      patch.object(win.tempfile, "NamedTemporaryFile", side_effect=rebuild_then_create)
                      as create):
                    code = editor_ab.main(args)
                create.assert_called_once()
                if os.name == "nt":
                    self.assertEqual(code, 2)
                    self.assertEqual(b.read_bytes(), b.name.encode())
                    self.assertEqual(json.loads(report.getvalue())["reason"], "input replacement denied")
                    self.assertEqual(set(destination.iterdir()), set())
                    self.assertEqual(set(measured.iterdir()), {b, rebuilt})
                    continue
                self.assertEqual(b.read_bytes(), b"rebuilt input")
                self.assertEqual(code, 2)
                reason = json.loads(report.getvalue())["reason"]
                if redirect and os.name != "nt":
                    self.assertIn("output aliases an input", reason)
                else:
                    self.assertIn("input file changed before publication", reason)
                self.assertEqual(set(destination.iterdir()), {output} if redirect else set())
                self.assertEqual(set(measured.iterdir()), {b})

    @unittest.skipUnless(os.name == "nt", "requires Windows file sharing")
    def test_publish_keeps_measured_inputs_open_during_replacement(self):
        with tempfile.TemporaryDirectory() as directory, redirect_stdout(io.StringIO()):
            root = Path(directory).resolve()
            probe, a, b, control, output = (
                root / name for name in ("probe.exe", "a.clap", "b.clap", "slow.clap", "runs.json")
            )
            binaries = (probe, a, b, control)
            args = ["win32", "--probe", str(probe), "--a", str(a), "--b", str(b),
                    "--control", f"close_ms={control}", "--out", str(output)]
            replace = Path.replace
            for target in binaries:
                with self.subTest(target=target):
                    for path in binaries:
                        path.write_bytes(path.name.encode())
                    with (patch.object(win, "collect", return_value=saved_runs()),
                          patch.object(Path, "replace", autospec=True,
                                       side_effect=lambda source, _: replace(source, target)) as move):
                        self.assertEqual(editor_ab.main(args), 2)
                    move.assert_called_once()
                    self.assertEqual(set(root.iterdir()), set(binaries))
                    self.assertEqual(target.read_bytes(), target.name.encode())
                    output.write_bytes(b"replacement")
                    replace(output, target)
                    self.assertEqual(target.read_bytes(), b"replacement")

    def test_publish_failure_keeps_existing_output_and_removes_temporary_file(self):
        with tempfile.TemporaryDirectory() as directory, redirect_stdout(io.StringIO()) as report:
            root = Path(directory)
            probe, a, b, output = (root / name for name in ("probe.exe", "a.clap", "b.clap", "runs.json"))
            originals = {path: path.name.encode() for path in (probe, a, b, output)}
            for path, contents in originals.items():
                path.write_bytes(contents)
            args = ["win32", "--probe", str(probe), "--a", str(a), "--b", str(b), "--out", str(output)]
            with (patch.object(win, "collect", return_value=saved_runs()),
                  patch.object(Path, "replace", side_effect=OSError("replace failed"))):
                self.assertEqual(editor_ab.main(args), 2)
            self.assertEqual(json.loads(report.getvalue())["reason"], "replace failed")
            self.assertEqual(set(root.iterdir()), set(originals))
            self.assertEqual(output.read_bytes(), originals[output])

    def test_replay_never_overwrites_its_input(self):
        with tempfile.TemporaryDirectory() as directory, redirect_stdout(io.StringIO()):
            path = Path(directory, "runs.json")
            payload = json.dumps(saved_runs()).encode()
            path.write_bytes(payload)
            self.assertEqual(editor_ab.main(["win32", "--evaluate", str(path), "--out", str(path)]), 0)
            self.assertEqual(path.read_bytes(), payload)

    def test_collector_runs_the_pinned_resolved_paths(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            probe, a, b, replacement = (
                root / name for name in ("probe.exe", "a.clap", "b.clap", "replacement.clap")
            )
            for path in (probe, a, b, replacement):
                path.write_bytes(path.name.encode())
            alias = root / "alias.clap"
            target = b
            real_resolve = Path.resolve

            def resolve(path):
                return real_resolve(target if path == alias else path)

            def calibrate():
                nonlocal target
                target = replacement
                return 10

            def run(argv, **kwargs):
                from subprocess import CompletedProcess

                if Path(argv[4]).name != a.name:
                    self.assertEqual(argv[4], str(b))
                Path(argv[6]).write_text(json.dumps(observation()), encoding="utf-8")
                return CompletedProcess(argv, 0)

            with patch.object(Path, "resolve", resolve), patch.object(win.subprocess, "run", run):
                win.collect(probe, a, alias, {}, 1, calibrate=calibrate)

    def test_collector_reuses_exact_reference_and_interleaves_fresh_processes(self):
        with tempfile.TemporaryDirectory() as directory:
            probe, a, b = (Path(directory, name) for name in ("probe.exe", "a.clap", "b.clap"))
            for path in (probe, a, b):
                path.write_bytes(path.name.encode())
            sequence = []

            def run(argv, **kwargs):
                from json import dumps
                from subprocess import CompletedProcess

                sequence.append(Path(argv[4]).name)
                Path(argv[6]).write_text(dumps(observation()), encoding="utf-8")
                return CompletedProcess(argv, 0)

            # Exercise the collector with the hashlib API available before Python 3.11.
            with patch.dict(vars(win.hashlib)), patch.object(win.subprocess, "run", side_effect=run):
                vars(win.hashlib).pop("file_digest", None)
                saved = win.collect(probe, a, b, {}, 2, calibrate=lambda: 10)
            self.assertEqual(sequence, ["a.clap", "b.clap", "a.clap", "a.clap", "a.clap", "b.clap"])
            self.assertEqual(list(saved["blocks"][0])[:3], ["a", "b", "aa"])
            self.assertEqual(list(saved["blocks"][1])[:3], ["aa", "a", "b"])
            self.assertEqual(saved["sha256"], {
                str(path.resolve()): win.hashlib.sha256(path.name.encode()).hexdigest()
                for path in (probe, a, b)
            })

    def test_collector_serializes_identically_across_hash_seeds(self):
        program = textwrap.dedent('''\
            import json
            import sys
            from pathlib import Path
            from subprocess import CompletedProcess
            from unittest.mock import patch
            import editor_ab_win as win
            from test_editor_ab_win import observation

            root = Path(sys.argv[1])
            def run(argv, **kwargs):
                Path(argv[6]).write_text(json.dumps(observation()), encoding="utf-8")
                return CompletedProcess(argv, 0)

            with patch.object(win.subprocess, "run", side_effect=run):
                saved = win.collect(root / "probe.exe", root / "a.clap", root / "b.clap",
                                    {"close_ms": root / "close.clap",
                                     "max_rss_mb": root / "rss.clap"}, 2, calibrate=lambda: 10)
            sys.stdout.buffer.write((win.saved_json(saved) + "\\n").encode("utf-8"))
            ''')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            for name in ("probe.exe", "a.clap", "b.clap", "close.clap", "rss.clap"):
                (root / name).write_bytes(name.encode())
            payloads = []
            for seed in ("1", "2", "42", "12345"):
                result = subprocess.run(
                    [sys.executable, "-c", program, str(root)],
                    cwd=Path(__file__).resolve().parent,
                    env={**os.environ, "PYTHONHASHSEED": seed},
                    capture_output=True, check=True, timeout=10,
                )
                payloads.append(result.stdout)
            self.assertTrue(all(payload == payloads[0] for payload in payloads))
            digests = json.loads(payloads[0])["sha256"]
            self.assertEqual(list(digests), sorted(digests))
            self.assertEqual(len(digests), 5)

    def test_collector_pins_every_input_before_hashing_and_releases_on_failure(self):
        for fail in (False, True):
            with self.subTest(fail=fail), tempfile.TemporaryDirectory() as directory:
                root = Path(directory).resolve()
                probe, a, b, control = (
                    root / name for name in ("probe.exe", "a.clap", "b.clap", "slow.clap")
                )
                inputs = (probe, a, b, control)
                for path in inputs:
                    path.write_bytes(path.name.encode())
                opened = {}

                def pin(path):
                    opened[path] = path.open("rb")
                    return opened[path]

                def assert_pinned():
                    self.assertEqual(set(opened), set(inputs))
                    self.assertTrue(all(not handle.closed for handle in opened.values()))

                hasher = win.hashlib.sha256

                def digest(*args):
                    assert_pinned()
                    return hasher(*args)

                def run(argv, **kwargs):
                    assert_pinned()
                    Path(argv[6]).write_text(json.dumps(observation()), encoding="utf-8")
                    return CompletedProcess(argv, 1 if fail else 0, stderr=b"failed observation")

                windows_os = Mock(wraps=os)
                windows_os.name = "nt"
                with (patch.object(win, "os", windows_os),
                      patch.object(win, "open_pinned_input", side_effect=pin),
                      patch.object(win.hashlib, "sha256", side_effect=digest),
                      patch.object(win.subprocess, "run", side_effect=run)):
                    if fail:
                        with self.assertRaisesRegex(ValueError, "failed observation"):
                            win.collect(probe, a, b, {"close_ms": control}, 2, calibrate=lambda: 10)
                    else:
                        win.collect(probe, a, b, {"close_ms": control}, 2, calibrate=lambda: 10)
                self.assertTrue(all(handle.closed for handle in opened.values()))

    def test_windows_pinning_denies_write_and_delete_sharing(self):
        import ctypes
        from ctypes import wintypes

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "input.clap"
            path.write_bytes(b"binary")
            kernel = Mock()
            kernel.CreateFileW.return_value = 123
            crt = Mock()
            crt.open_osfhandle.side_effect = lambda *_: os.open(path, os.O_RDONLY)
            windows_os = Mock(wraps=os)
            windows_os.O_RDONLY = os.O_RDONLY
            windows_os.O_BINARY = 0x8000
            with (patch.object(ctypes, "WinDLL", return_value=kernel, create=True),
                  patch.dict(sys.modules, msvcrt=crt), patch.object(win, "os", windows_os)):
                with win.open_pinned_input(path) as handle:
                    self.assertEqual(handle.read(), b"binary")
                self.assertTrue(handle.closed)
                kernel.CreateFileW.assert_called_once_with(
                    str(path), 0x80000000, 0x00000001, None, 3, 0x80, None)
                kernel.CloseHandle.assert_not_called()
                crt.open_osfhandle.side_effect = OSError("descriptor conversion failed")
                with self.assertRaisesRegex(OSError, "descriptor conversion failed"):
                    win.open_pinned_input(path)
                kernel.CloseHandle.assert_called_once_with(123)
                kernel.CreateFileW.return_value = wintypes.HANDLE(-1).value
                with (patch.object(ctypes, "get_last_error", return_value=32, create=True),
                      patch.object(ctypes, "WinError", return_value=OSError("sharing violation"), create=True)):
                    with self.assertRaisesRegex(OSError, "sharing violation"):
                        win.open_pinned_input(path)
                self.assertEqual(crt.open_osfhandle.call_count, 2)

    def test_main_keeps_collection_pins_until_publication_and_closes_after_failure(self):
        for fail in (False, True):
            with (self.subTest(fail=fail), tempfile.TemporaryDirectory() as directory,
                  redirect_stdout(io.StringIO())):
                root = Path(directory).resolve()
                probe, a, b, control, output = (
                    root / name for name in ("probe.exe", "a.clap", "b.clap", "slow.clap", "runs.json")
                )
                inputs = (probe, a, b, control)
                for path in inputs:
                    path.write_bytes(path.name.encode())
                output.write_bytes(b"previous observations")
                opened = {path: [] for path in inputs}
                outer = {}

                def pin(path):
                    handle = path.open("rb")
                    opened[path].append(handle)
                    outer.setdefault(path, handle)
                    return handle

                def run(argv, **kwargs):
                    self.assertTrue(all(not handle.closed for handle in outer.values()))
                    Path(argv[6]).write_text(json.dumps(observation()), encoding="utf-8")
                    return CompletedProcess(argv, 0)

                replace = Path.replace

                def publish(source, target):
                    self.assertEqual(set(outer), set(inputs))
                    self.assertTrue(all(not handle.closed for handle in outer.values()))
                    self.assertTrue(all(len(handles) == 3 for handles in opened.values()))
                    if fail:
                        raise OSError("publication failed")
                    return replace(source, target)

                windows_os = Mock(wraps=os)
                windows_os.name = "nt"
                args = ["win32", "--probe", str(probe), "--a", str(a), "--b", str(b),
                        "--control", f"close_ms={control}", "--out", str(output)]
                collect = win.collect

                def collect_with_fixed_calibration(*args):
                    return collect(*args, calibrate=lambda: 10)

                with (patch.object(win, "os", windows_os),
                      patch.object(win, "open_pinned_input", side_effect=pin),
                      patch.object(win, "collect", side_effect=collect_with_fixed_calibration),
                      patch.object(win.subprocess, "run", side_effect=run),
                      patch.object(Path, "replace", autospec=True, side_effect=publish) as move):
                    self.assertEqual(editor_ab.main(args), 2 if fail else 3)
                move.assert_called_once()
                self.assertTrue(all(handle.closed for handles in opened.values() for handle in handles))
                if fail:
                    self.assertEqual(output.read_bytes(), b"previous observations")
                else:
                    self.assertIn("sha256", json.loads(output.read_text(encoding="utf-8")))
                self.assertEqual(set(root.iterdir()), {*inputs, output})

    @unittest.skipUnless(os.name == "nt", "requires Windows file sharing")
    def test_collection_denies_change_and_restore_between_blocks(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            probe, a, b, control = (
                root / name for name in ("probe.exe", "a.clap", "b.clap", "slow.clap")
            )
            inputs = (probe, a, b, control)
            for path in inputs:
                path.write_bytes(path.name.encode())
            replacement = root / "replacement"
            replacement.write_bytes(b"different binary")
            calibrations = 0

            def calibrate():
                nonlocal calibrations
                calibrations += 1
                if calibrations == 3:
                    for path in inputs:
                        original = path.read_bytes()
                        with self.assertRaises(OSError):
                            path.write_bytes(b"different binary")
                        with self.assertRaises(OSError):
                            replacement.replace(path)
                        self.assertEqual(path.read_bytes(), original)
                return 10

            def run(argv, **kwargs):
                Path(argv[6]).write_text(json.dumps(observation()), encoding="utf-8")
                return CompletedProcess(argv, 0)

            with patch.object(win.subprocess, "run", side_effect=run):
                saved = win.collect(probe, a, b, {"close_ms": control}, 2, calibrate=calibrate)
            self.assertEqual(calibrations, 4)
            for path in inputs:
                self.assertEqual(saved["sha256"][str(path)], win.hashlib.sha256(path.name.encode()).hexdigest())
                path.write_bytes(b"different binary")
                path.write_bytes(path.name.encode())
                replacement.write_bytes(path.name.encode())
                replacement.replace(path)

    @unittest.skipUnless(os.name == "nt", "requires Windows file sharing")
    def test_failed_observation_releases_inputs_without_publishing(self):
        with tempfile.TemporaryDirectory() as directory, redirect_stdout(io.StringIO()) as report:
            root = Path(directory).resolve()
            probe, a, b, control, output = (
                root / name for name in ("probe.exe", "a.clap", "b.clap", "slow.clap", "runs.json")
            )
            inputs = (probe, a, b, control)
            for path in inputs:
                path.write_bytes(path.name.encode())
            output.write_bytes(b"previous observations")
            args = ["win32", "--probe", str(probe), "--a", str(a), "--b", str(b),
                    "--control", f"close_ms={control}", "--out", str(output)]
            with patch.object(win.subprocess, "run", return_value=CompletedProcess([], 1, stderr=b"bad run")):
                self.assertEqual(editor_ab.main(args), 2)
            self.assertIn("bad run", json.loads(report.getvalue())["reason"])
            self.assertEqual(output.read_bytes(), b"previous observations")
            for path in inputs:
                path.write_bytes(b"replacement")
                replacement = root / "replacement"
                replacement.write_bytes(path.name.encode())
                replacement.replace(path)
            self.assertEqual(set(root.iterdir()), {*inputs, output})


if __name__ == "__main__":
    unittest.main()
