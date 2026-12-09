"""Synthetic controls for the HWND receipt, paired floor and comparison."""
import copy
import io
import json
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch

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
        "schema_version": 2, "platform": "win32", "architecture": "x64",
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


class WindowsJudgeTest(unittest.TestCase):
    def test_a_a_with_sensitive_controls(self):
        report, code = win.evaluate(saved_runs())
        self.assertEqual(code, 0)
        self.assertEqual(set(report["metrics"]), set(win.THRESHOLDS))
        self.assertTrue(all(row["control_hits"] == 10 for row in report["metrics"].values()))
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
        # One 0.0001 ms increment in the saved total spans 32 events.
        for event, verdict, code in ((0.899996875, "smoke pass", 0),
                                     (0.9, "smoke pass", 0),
                                     (0.900003125, "INSENSITIVE", 3)):
            for a, aa in ((0.7, event), (event, 0.7)):
                with self.subTest(a=a, aa=aa):
                    saved = saved_runs()
                    for block in saved["blocks"]:
                        for arm, timing in (("a", a), ("aa", aa), ("b", a)):
                            block[arm]["steps"][0].update(
                                event_ms_total=32 * timing, event_ms=[timing] * 32,
                            )

                    report, actual_code = self.evaluate_saved(saved)
                    row = report["metrics"][metric]
                    self.assertEqual(row["aa_offset"], aa - a)
                    self.assertEqual(row["aa_iqr"], 0)
                    self.assertEqual((row["control_hits"], row["control_count"]), (10, 10))
                    self.assertEqual((report["verdict"], actual_code), (verdict, code))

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

    def test_missing_or_undetectable_control_is_insensitive(self):
        for metric in win.THRESHOLDS:
            with self.subTest(metric=metric):
                saved = saved_runs()
                for i, block in enumerate(saved["blocks"]):
                    if i < 2:
                        block["controls"][metric] = observation()
                report, code = win.evaluate(saved)
                self.assertEqual(code, 3)
                self.assertEqual(report["metrics"][metric]["verdict"], "INSENSITIVE")

    def test_consistent_a_a_offset_is_insensitive(self):
        for metric, threshold in win.THRESHOLDS.items():
            with self.subTest(metric=metric):
                saved = saved_runs({metric: threshold * 1.1})
                for block in saved["blocks"]:
                    block["aa"] = observation(**{metric: threshold * 1.1})
                    block["controls"][metric] = observation(**{metric: threshold * 3})
                report, code = win.evaluate(saved)
                self.assertEqual(code, 3)
                self.assertEqual(report["metrics"][metric]["verdict"], "INSENSITIVE")

    def test_absent_control_records_count_as_misses(self):
        saved = saved_runs()
        for block in saved["blocks"][:2]:
            del block["controls"]["close_ms"]
        report, code = win.evaluate(saved)
        row = report["metrics"]["close_ms"]
        self.assertEqual((row["control_hits"], row["control_count"]), (8, 10))
        self.assertEqual(row["verdict"], "INSENSITIVE")
        self.assertEqual(code, 3)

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
        with tempfile.TemporaryDirectory() as directory, redirect_stdout(io.StringIO()) as output:
            path = Path(directory, "runs.json")
            path.write_text(json.dumps(saved), encoding="utf-8")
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


if __name__ == "__main__":
    unittest.main()
