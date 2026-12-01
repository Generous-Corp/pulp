#!/usr/bin/env python3
"""reaper_perf_capture.py / perf_metrics.py: metric extraction, the A/A floor,
quality invariants, SDK-ref pairing, privacy, and the CLI's --help / dry run.

No REAPER is launched. The trace_processor test feeds a synthetic Chrome-JSON
trace through the real pinned binary when it is installed and says SKIP
otherwise; every other test is pure Python.
"""
from __future__ import annotations

import json
import os
import plistlib
import random
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / "scripts"))
import perf_metrics as pm  # noqa: E402
import reaper_perf_capture as rpc  # noqa: E402

CLI = HERE / "reaper_perf_capture.py"
GROUPS = pm.validate_groups(pm.DEFAULT_SLICE_GROUPS)


def slice_row(name, ts, dur_ms, self_ms=None):
    dur = int(dur_ms * 1e6)
    return (name, ts, dur, int((self_ms if self_ms is not None else dur_ms) * 1e6))


def rounds(values: dict[str, list[float]]) -> list[dict[str, float]]:
    n = len(next(iter(values.values())))
    return [{k: v[i] for k, v in values.items()} for i in range(n)]


class GroupConfigTests(unittest.TestCase):
    def test_defaults_cover_lifecycle_editor_and_first_frame(self):
        names = {s for g in GROUPS.values() for s in g["slices"]}
        for required in ("clap_init", "clap_activate", "vst3_initialize", "au_v2_initialize",
                         "vst3_create_view", "editor_first_frame", "gpu_present",
                         "yoga_build", "frame_callback_pump", "editor_pump_listeners"):
            self.assertIn(required, names)
        self.assertFalse(GROUPS["lifecycle"]["timer_driven"])
        self.assertTrue(GROUPS["paint"]["timer_driven"])

    def test_add_slice_and_counter_extend_a_group(self):
        groups = pm.load_groups(None, ["vellum:vellum_mount", "vellum:counter=vellum_rss_mib"])
        self.assertEqual(groups["vellum"]["slices"], ["vellum_mount"])
        self.assertEqual(groups["vellum"]["counters"], ["vellum_rss_mib"])
        self.assertIn("lifecycle", groups)

    def test_rejects_bad_names_and_double_membership(self):
        with self.assertRaises(pm.ConfigError):
            pm.validate_groups({"g": ["bad'name"]})
        with self.assertRaises(pm.ConfigError):
            pm.validate_groups({"a": ["x"], "b": ["x"]})
        with self.assertRaises(pm.ConfigError):
            pm.load_groups(None, ["no-colon"])

    def test_expectations_default_per_format_and_unknown_names_refused(self):
        exp = pm.load_expectations("clap", [], None, True, GROUPS)
        self.assertEqual(exp["cold"], ["clap_init", "clap_activate"])
        self.assertEqual(exp["warm"], ["clap_init", "clap_activate"])
        self.assertEqual(pm.load_expectations("clap", [], None, False, GROUPS)["cold"], [])
        with self.assertRaises(pm.ConfigError):
            pm.load_expectations("clap", ["not_a_grouped_slice"], None, True, GROUPS)


class SqlAndParseTests(unittest.TestCase):
    def test_query_names_every_slice_and_escapes(self):
        groups = pm.validate_groups({"g": {"slices": ["clap_init"], "counters": ["rss"]}})
        q = pm.build_query(groups)
        self.assertIn("'clap_init'", q)
        self.assertIn("'rss value'", q)
        self.assertIn("traced_buf_write_wrap_count", q)
        self.assertIn("s.dur - COALESCE(cs.d, 0)", q)

    def test_parse_rows_and_reject_malformed(self):
        out = "\n".join([
            '"col"',
            f'"{pm.MARKER}|slice|clap_init|100|2500000|2000000"',
            f'"{pm.MARKER}|counter|rss value|120|42.0"',
            f'"{pm.MARKER}|stat|traced_buf_write_wrap_count|3"',
        ])
        slices, counters, stats = pm.parse_rows(out)
        self.assertEqual(slices, [("clap_init", 100, 2500000, 2000000)])
        self.assertEqual(counters, [("rss", 120, 42.0)])
        self.assertEqual(stats, {"traced_buf_write_wrap_count": 3})
        with self.assertRaises(ValueError):
            pm.parse_rows(f'"{pm.MARKER}|slice|x|1"')


class AggregateTests(unittest.TestCase):
    def sample(self):
        return [slice_row("clap_init", 1000, 3.0, 2.0), slice_row("clap_activate", 2000, 1.0),
                slice_row("editor_first_frame", 3000, 40.0),
                slice_row("clap_init", 9000, 0.5), slice_row("clap_activate", 9500, 0.25),
                slice_row("editor_first_frame", 9900, 10.0),
                ("gpu_submit", 9990, -1, -1)]

    def test_cold_warm_split_counts_and_percentiles(self):
        t = pm.aggregate_trace(GROUPS, self.sample(), [], {}, editor_measured=True)
        cold, warm = t["scenarios"]["cold"]["slices"], t["scenarios"]["warm"]["slices"]
        self.assertEqual(cold["clap_init"]["count"], 1)
        self.assertEqual(cold["clap_init"]["total_wall_ms"], 3.0)
        self.assertEqual(cold["clap_init"]["self_wall_ms"], 2.0)
        self.assertEqual(warm["clap_init"]["total_wall_ms"], 0.5)
        self.assertEqual(warm["editor_first_frame"]["total_wall_ms"], 10.0)
        session = t["scenarios"]["session"]["slices"]
        self.assertEqual(session["editor_first_frame"]["count"], 2)
        self.assertEqual(session["editor_first_frame"]["p50_wall_ms"], 10.0)
        self.assertEqual(session["editor_first_frame"]["p95_wall_ms"], 40.0)
        # An unfinished slice is reported, never folded into a total.
        self.assertEqual(session["gpu_submit"]["incomplete"], 1)
        self.assertEqual(session["gpu_submit"]["status"], "not_observed")

    def test_absent_slice_is_not_observed_not_zero_cost(self):
        t = pm.aggregate_trace(GROUPS, self.sample(), [], {}, editor_measured=True)
        entry = t["scenarios"]["session"]["slices"]["vst3_initialize"]
        self.assertEqual(entry["status"], "not_observed")
        self.assertIsNone(entry["total_wall_ms"])

    def test_editor_slices_inconclusive_when_editor_not_measured(self):
        t = pm.aggregate_trace(GROUPS, self.sample(), [], {}, editor_measured=False,
                               editor_reason="display locked")
        entry = t["scenarios"]["session"]["slices"]["editor_first_frame"]
        self.assertEqual(entry["status"], "inconclusive")
        self.assertIsNone(entry["count"])
        flat = pm.flatten_round(None, {"status": "ok", "trace": {**t, "status": "ok"}})
        self.assertNotIn("trace.session.slice.editor_first_frame.count", flat)
        self.assertEqual(flat["trace.cold.slice.clap_init.count"], 1.0)

    def test_no_split_without_a_second_instance(self):
        t = pm.aggregate_trace(GROUPS, [slice_row("clap_init", 10, 1.0)], [], {},
                               editor_measured=False)
        self.assertEqual(t["scenarios"]["warm"]["status"], "unsplit")

    def test_missing_expected_slice_fails(self):
        exp = {"cold": ["clap_init", "vst3_initialize"], "warm": [], "session": []}
        t = pm.aggregate_trace(GROUPS, self.sample(), [], {}, editor_measured=True,
                               expectations=exp)
        self.assertEqual(t["expectations"]["status"], "fail")
        self.assertEqual(t["expectations"]["missing"], ["cold:vst3_initialize"])

    def test_default_expectations_fail_when_lifecycle_is_wholly_absent(self):
        # With no lifecycle span at all the cold/warm split is unavailable; the
        # session expectation still catches it instead of reading unverifiable.
        exp = pm.load_expectations("clap", [], None, True, GROUPS)
        self.assertEqual(exp["session"], ["clap_init", "clap_activate"])
        t = pm.aggregate_trace(GROUPS, [slice_row("editor_first_frame", 10, 5.0)], [], {},
                               editor_measured=True, expectations=exp)
        self.assertEqual(t["scenarios"]["cold"]["status"], "unsplit")
        self.assertEqual(t["expectations"]["status"], "fail")
        self.assertIn("session:clap_init", t["expectations"]["missing"])

    def test_editor_expectation_unverifiable_not_failed_when_locked(self):
        exp = {"cold": [], "warm": [], "session": ["editor_first_frame"]}
        t = pm.aggregate_trace(GROUPS, self.sample(), [], {}, editor_measured=False,
                               expectations=exp)
        self.assertEqual(t["expectations"]["status"], "inconclusive")

    def test_truncated_trace_contributes_no_metrics(self):
        t = pm.aggregate_trace(GROUPS, self.sample(), [], {"traced_buf_write_wrap_count": 2},
                               editor_measured=True)
        self.assertTrue(t["integrity"]["truncated"])
        self.assertEqual(pm.flatten_round(None, {"status": "ok", "trace": {**t, "status": "ok"}}),
                         {})


class CompareTests(unittest.TestCase):
    BASE = {"ship.idle.cpu_ms": [100.0, 104.0, 98.0, 101.0, 99.0],
            "trace.cold.slice.clap_init.count": [1.0] * 5,
            "trace.cold.slice.clap_init.total_ms": [3.0, 3.2, 2.9, 3.1, 3.0],
            "ship.cold.instantiate_wall_ms": [5.0, 9.0, 4.0, 6.0, 5.5]}

    def test_aa_pair_is_not_flagged(self):
        # Negative control, half one: the same build against itself.
        a = rounds(self.BASE)
        a2 = rounds({k: [v + 0.5 * (i % 2) for i, v in enumerate(vals)]
                     for k, vals in self.BASE.items()})
        result = pm.compare(a, a2, mode="aa")
        self.assertEqual(result["flagged"], [])
        self.assertEqual(result["verdict"], "within_noise")
        m = result["metrics"]["ship.idle.cpu_ms"]
        # The floor is read from the baseline only, in the median statistic.
        sigma = pm.mad_sigma(self.BASE["ship.idle.cpu_ms"])
        self.assertAlmostEqual(m["noise_floor"],
                               pm.K_TABLE[0.05][5] * 1.2533 * sigma * (2 / 5) ** 0.5)

    def test_injected_regression_above_floor_is_flagged(self):
        # Negative control, half two: +30 ms idle CPU against a baseline sigma of ~3 ms.
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.idle.cpu_ms": [130.0, 133.0, 129.0, 131.0, 130.0]})
        result = pm.compare(base, cand)
        self.assertIn("ship.idle.cpu_ms", result["regressions"])
        self.assertEqual(result["verdict"], "regression")
        m = result["metrics"]["ship.idle.cpu_ms"]
        self.assertGreater(abs(m["delta"]), m["noise_floor"])

    def test_noisy_candidate_cannot_widen_the_floor(self):
        # The old floor took the largest delta of ANY pair, so a noisy candidate
        # hid its own regression. The baseline-only floor does not move.
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.idle.cpu_ms": [180.0, 120.0, 135.0, 300.0, 125.0]})
        result = pm.compare(base, cand)
        self.assertIn("ship.idle.cpu_ms", result["regressions"])
        self.assertIn("ship.idle.cpu_ms", result["spread_growth"])

    def test_count_change_flags_with_zero_floor(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "trace.cold.slice.clap_init.count": [2.0] * 5})
        self.assertIn("trace.cold.slice.clap_init.count", pm.compare(base, cand)["flagged"])

    def test_wall_time_never_decides(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.cold.instantiate_wall_ms": [500.0] * 5})
        result = pm.compare(base, cand)
        m = result["metrics"]["ship.cold.instantiate_wall_ms"]
        self.assertFalse(m["decides"])
        self.assertFalse(m["flagged"])
        self.assertEqual(result["verdict"], "within_noise")

    def test_too_few_runs_is_inconclusive_never_flagged(self):
        base = rounds({"ship.idle.cpu_ms": [100.0, 101.0]})
        cand = rounds({"ship.idle.cpu_ms": [500.0, 501.0]})
        result = pm.compare(base, cand)
        self.assertEqual(result["flagged"], [])
        self.assertEqual(result["verdict"], "inconclusive")
        self.assertEqual(result["insufficient_runs"], ["ship.idle.cpu_ms"])

    def test_vanished_slice_is_a_fail_not_an_improvement(self):
        base = rounds({**self.BASE, "trace.session.slice.gpu_present.count": [60.0] * 5,
                       "trace.session.slice.gpu_present.total_ms": [12.0] * 5})
        cand = rounds({**self.BASE, "trace.session.slice.gpu_present.count": [0.0] * 5})
        result = pm.compare(base, cand)
        self.assertEqual(result["verdict"], "fail")
        self.assertEqual(result["presence_changed"], ["trace.session.slice.gpu_present.count"])
        self.assertEqual(result["metrics"]["trace.session.slice.gpu_present.count"]["direction"],
                         "vanished")
        self.assertIn("trace.session.slice.gpu_present.total_ms", result["one_sided"])

    def test_one_sided_deciding_metric_is_inconclusive(self):
        base = rounds(self.BASE)
        cand = rounds({k: v for k, v in self.BASE.items() if k != "ship.idle.cpu_ms"})
        result = pm.compare(base, cand)
        self.assertEqual(result["one_sided"], ["ship.idle.cpu_ms"])
        self.assertEqual(result["verdict"], "inconclusive")

    def test_counts_absent_on_both_sides_do_not_decide(self):
        base = rounds({**self.BASE, "trace.session.slice.vst3_initialize.count": [0.0] * 5})
        result = pm.compare(base, base)
        self.assertEqual(result["metrics"]["trace.session.slice.vst3_initialize.count"]["status"],
                         "absent_both")
        self.assertFalse(result["metrics"]["trace.session.slice.vst3_initialize.count"]["decides"])

    def test_decide_globs_narrow_the_deciding_set(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.idle.cpu_ms": [130.0, 133.0, 129.0, 131.0, 130.0]})
        result = pm.compare(base, cand, decide=["trace.*"])
        self.assertFalse(result["metrics"]["ship.idle.cpu_ms"]["decides"])
        self.assertEqual(result["regressions"], [])

    def test_improvement_is_reported_not_a_regression(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.idle.cpu_ms": [60.0, 61.0, 59.0, 60.5, 60.0]})
        result = pm.compare(base, cand)
        self.assertEqual(result["metrics"]["ship.idle.cpu_ms"]["direction"], "improvement")
        self.assertEqual(result["verdict"], "changed")


class StatisticalTests(unittest.TestCase):
    """Seeded simulations of the comparison rule on Gaussian noise. The rates
    asserted here are the ones the tool's caveat states."""
    N, TRIALS = 10, 400

    def rate(self, shift: float, seed: int) -> float:
        rng = random.Random(seed)
        hits = 0
        for _ in range(self.TRIALS):
            b = [{"m.total_ms": 10.0 + rng.gauss(0, 1)} for _ in range(self.N)]
            c = [{"m.total_ms": 10.0 + shift + rng.gauss(0, 1)} for _ in range(self.N)]
            hits += bool(pm.compare(b, c)["flagged"])
        return hits / self.TRIALS

    def test_two_sigma_shift_is_detected_at_n10(self):
        # Calibrated rate about 0.80; assert at least 0.70 over 400 seeded trials.
        self.assertGreaterEqual(self.rate(2.0, seed=11), 0.70)

    def test_aa_false_flag_rate_at_n10(self):
        # Calibrated alpha 0.05 per metric; assert at most 0.09 over 400 seeded trials.
        self.assertLessEqual(self.rate(0.0, seed=12), 0.09)

    def test_aa_mode_tolerates_its_expected_false_flags(self):
        limit = rpc.aa_flag_limit(40, 0.05)
        self.assertGreaterEqual(limit, 2)
        self.assertLess(limit, 10)


class QualityTests(unittest.TestCase):
    def test_event_driven_counts_must_repeat_timer_counts_may_vary(self):
        steady = rounds({"trace.session.slice.clap_init.count": [2.0, 2.0, 2.0],
                         "trace.session.slice.gpu_submit.count": [60.0, 61.0, 59.0]})
        report = pm.quality_report(GROUPS, {"A": steady}, None)
        self.assertTrue(report["ok"])
        self.assertEqual(report["builds"]["A"]["timer_driven_varying"],
                         ["trace.session.slice.gpu_submit.count"])
        flaky = rounds({"trace.session.slice.clap_init.count": [2.0, 3.0, 2.0]})
        self.assertFalse(pm.quality_report(GROUPS, {"A": flaky}, None)["ok"])

    def test_timer_driven_is_per_slice(self):
        # scripted_ui_document_load sits in the timer-driven js group but is
        # event-driven itself, so a varying count fails determinism.
        self.assertFalse(pm.is_timer_driven(GROUPS, "scripted_ui_document_load"))
        self.assertTrue(pm.is_timer_driven(GROUPS, "frame_callback_pump"))
        flaky = rounds({"trace.session.slice.scripted_ui_document_load.count": [1.0, 2.0, 1.0]})
        self.assertFalse(pm.quality_report(GROUPS, {"A": flaky}, None)["ok"])

    def test_fewer_frames_is_a_quality_change_not_a_speedup(self):
        base = rounds({"trace.frames.count": [60.0, 61.0, 60.0, 60.0]})
        cand = rounds({"trace.frames.count": [20.0, 21.0, 20.0, 20.0]})
        comparison = pm.compare(base, cand)
        report = pm.quality_report(GROUPS, {"baseline": base, "candidate": cand}, comparison)
        self.assertFalse(report["ok"])
        self.assertEqual(report["quality_counts_moved"], ["trace.frames.count"])

    def test_vanished_present_count_fails_quality(self):
        base = rounds({"trace.session.slice.gpu_present.count": [60.0] * 4})
        cand = rounds({"trace.session.slice.gpu_present.count": [0.0] * 4})
        report = pm.quality_report(GROUPS, {"b": base, "c": cand}, pm.compare(base, cand))
        self.assertFalse(report["ok"])

    def test_editor_without_frame_counts_is_not_vacuously_ok(self):
        rounds_ = rounds({"trace.session.slice.clap_init.count": [2.0, 2.0, 2.0]})
        report = pm.quality_report(GROUPS, {"A": rounds_}, None, editor_requested=True)
        self.assertIsNone(report["ok"])
        self.assertEqual(report["visual_parity"], "not_checked")
        self.assertEqual(report["audio_parity"], "not_checked")


class SdkRefTests(unittest.TestCase):
    INFO = {"product": {"source_git_sha": "p1", "source_git_dirty": False},
            "pulp_sdk": {"version": "1.262.0", "source_git_sha": None,
                         "provenance_kind": "source-tree"},
            "runtime_pins": {"pulp": {"source_git_sha": "abc", "source_git_dirty": False}}}

    def test_same_ref_accepted_other_cases_refused(self):
        a = pm.bundle_sdk_ref(self.INFO)
        self.assertEqual(a["source_git_sha"], "abc")
        self.assertTrue(pm.sdk_refs_match(a, dict(a))[0])
        self.assertFalse(pm.sdk_refs_match(a, {**a, "source_git_sha": "def"})[0])
        self.assertFalse(pm.sdk_refs_match(a, {**a, "version": "1.263.0"})[0])
        self.assertFalse(pm.sdk_refs_match(a, {**a, "dirty": True})[0])
        self.assertFalse(pm.sdk_refs_match(a, {**a, "product_dirty": True})[0])
        self.assertFalse(pm.sdk_refs_match(a, {**a, "product_source_git_sha": "p2"})[0])
        self.assertFalse(pm.sdk_refs_match(a, None)[0])

    def test_version_only_refs_do_not_match(self):
        a = {"version": "1.262.0", "source_git_sha": None}
        ok, why = pm.sdk_refs_match(a, dict(a))
        self.assertFalse(ok)
        self.assertIn("unverifiable", why)


class VerdictTests(unittest.TestCase):
    def comparison(self, **over):
        base = rounds(CompareTests.BASE)
        result = pm.compare(base, base)
        result.update(over)
        return result

    def run_(self, status="ok"):
        return {"status": status}

    def test_verdict_to_exit_code(self):
        self.assertEqual(rpc.exit_code("within_noise"), 0)
        self.assertEqual(rpc.exit_code("changed"), 0)
        for v in ("regression", "fail", "quality_changed"):
            self.assertEqual(rpc.exit_code(v), 1)
        for v in ("inconclusive", "aa_noisy", "anything else"):
            self.assertEqual(rpc.exit_code(v), 3)

    def test_inconclusive_launch_never_yields_within_noise(self):
        v = rpc.decide_verdict("compare", [self.run_("ok"), self.run_("inconclusive")],
                               self.comparison(), {"ok": True}, [])
        self.assertEqual(v, "inconclusive")

    def test_unchecked_quality_and_leftover_reaper_are_inconclusive(self):
        self.assertEqual(rpc.decide_verdict("compare", [self.run_()], self.comparison(),
                                            {"ok": None}, []), "inconclusive")
        self.assertEqual(rpc.decide_verdict("compare", [self.run_()], self.comparison(),
                                            {"ok": True}, [1234]), "inconclusive")

    def test_fail_and_quality_outrank_everything(self):
        self.assertEqual(rpc.decide_verdict("compare", [self.run_("fail")], self.comparison(),
                                            {"ok": True}, []), "fail")
        self.assertEqual(rpc.decide_verdict("compare", [self.run_()], self.comparison(),
                                            {"ok": False}, []), "quality_changed")

    def test_aa_mode_flags_beyond_the_binomial_limit_are_noisy(self):
        comp = self.comparison()
        comp["flagged"] = [f"m{i}" for i in range(20)]
        self.assertEqual(rpc.decide_verdict("aa", [self.run_()], comp, {"ok": True}, []),
                         "aa_noisy")


class LaunchClassificationTests(unittest.TestCase):
    def test_locked_display_with_editor_is_inconclusive(self):
        measured, reason = rpc.editor_state(True, locked=True, opened=True)
        self.assertFalse(measured)
        self.assertIn("locked", reason)
        run = {"kind": "ship", "status": "ok", "reasons": [],
               "editor": {"status": "inconclusive", "reason": reason},
               "process": {"idle": {"status": "ok", "window_s": 30}},
               "scenarios": {"cold": {"status": "ok"}, "warm": {"status": "ok"}}}
        rpc.classify_run(run, editor_requested=True)
        self.assertEqual(run["status"], "inconclusive")
        self.assertTrue(rpc.editor_state(True, locked=False, opened=True)[0])
        self.assertFalse(rpc.editor_state(True, locked=False, opened=False)[0])

    def test_unverifiable_expectation_makes_the_run_inconclusive(self):
        run = {"kind": "trace", "status": "ok", "reasons": [],
               "editor": {"status": "not_requested", "reason": ""},
               "trace": {"status": "ok", "integrity": {"truncated": False},
                         "expectations": {"status": "inconclusive", "missing": [],
                                          "unverifiable": ["cold:clap_init"]}},
               "scenarios": {}}
        rpc.classify_run(run, editor_requested=False)
        self.assertEqual(run["status"], "inconclusive")

    def test_missing_expectation_fails_the_run(self):
        run = {"kind": "trace", "status": "ok", "reasons": [],
               "editor": {"status": "not_requested", "reason": ""},
               "trace": {"status": "ok", "integrity": {"truncated": False},
                         "expectations": {"status": "fail", "missing": ["session:clap_init"],
                                          "unverifiable": []}},
               "scenarios": {}}
        rpc.classify_run(run, editor_requested=False)
        self.assertEqual(run["status"], "fail")

    def test_cut_short_idle_window_is_inconclusive(self):
        run = {"kind": "ship", "status": "ok", "reasons": [],
               "editor": {"status": "not_requested", "reason": ""},
               "process": {"idle": {"status": "inconclusive", "window_s": 30,
                                    "reason": "the launch cap cut the idle window short"}},
               "scenarios": {}}
        rpc.classify_run(run, editor_requested=False)
        self.assertEqual(run["status"], "inconclusive")

    def test_empty_rate_is_subtracted_from_step_cpu(self):
        runs = [{"kind": "empty", "process": {"idle": {"status": "ok", "cpu_ms": 4800.0,
                                                        "window_s": 30}}},
                {"kind": "ship", "scenarios": {"cold": {"load_cpu_ms": 50.0, "load_span_s": 0.1}}}]
        rate = rpc.apply_empty_rate(runs)
        self.assertEqual(rate, 160.0)
        self.assertEqual(runs[1]["scenarios"]["cold"]["load_cpu_net_ms"], 34.0)


class AssembleTests(unittest.TestCase):
    def args(self, **over):
        import argparse
        base = dict(runs=3, editor=False, idle_seconds=30, settle_seconds=2,
                    no_empty_baseline=False, frame_span="plugin_editor_frame",
                    floor_multiplier=1.0, min_runs=3, alpha=0.05, decide=[])
        base.update(over)
        return argparse.Namespace(**base)

    def runs(self, label_values, editor_status="not_requested"):
        out = []
        for label, values in label_values.items():
            for rnd, v in enumerate(values):
                out.append({"kind": "ship", "label": label, "round": rnd, "status": "ok",
                            "reasons": [], "host_load": {"before": [1, 1, 1], "after": [1, 1, 1]},
                            "editor": {"status": editor_status, "reason": ""},
                            "process": {"idle": {"status": "ok", "cpu_ms": v, "window_s": 30}},
                            "scenarios": {}})
        return out

    def test_assemble_aa_within_noise(self):
        runs = self.runs({"A": [100.0, 102.0, 101.0], "A'": [101.0, 100.0, 102.0]})
        doc = rpc.assemble("aa", self.args(), GROUPS, {"A": {}}, runs, ["A", "A'"],
                           running_pids=lambda: [])
        self.assertEqual(doc["verdict"], "within_noise")
        self.assertIn("quality", doc)
        self.assertEqual(doc["quality"]["visual_parity"], "not_checked")

    def test_assemble_editor_requested_but_unmeasured_is_inconclusive(self):
        runs = self.runs({"baseline": [100.0, 102.0, 101.0], "candidate": [101.0, 100.0, 102.0]})
        for r in runs:
            r["status"] = "inconclusive"
        doc = rpc.assemble("compare", self.args(editor=True), GROUPS,
                           {"baseline": {}, "candidate": {}}, runs, ["baseline", "candidate"],
                           running_pids=lambda: [])
        self.assertEqual(doc["verdict"], "inconclusive")
        self.assertEqual(rpc.exit_code(doc["verdict"]), 3)


class GlobTests(unittest.TestCase):
    def test_glob_slices_are_queried_and_reported_per_name(self):
        groups = pm.load_groups(None, ["scripts:script_*"])
        self.assertIn("s.name GLOB 'script_*'", pm.build_query(groups))
        rows = [slice_row("script_compile", 10, 1.0), slice_row("script_execute", 20, 2.0)]
        t = pm.aggregate_trace(groups, rows, [], {}, editor_measured=True)
        session = t["scenarios"]["session"]["slices"]
        # script_execute is listed exactly in the js group, so it stays there.
        self.assertEqual(session["script_execute"]["group"], "js")
        self.assertEqual(session["script_compile"]["pattern"], "script_*")
        self.assertEqual(session["script_compile"]["count"], 1)

    def test_unmatched_glob_is_not_observed_and_can_be_expected(self):
        groups = pm.load_groups(None, ["scripts:script_*"])
        exp = pm.load_expectations("", ["script_*"], None, False, groups)
        t = pm.aggregate_trace(groups, [slice_row("clap_init", 1, 1.0)], [], {},
                               editor_measured=True, expectations=exp)
        self.assertEqual(t["scenarios"]["session"]["slices"]["script_*"]["status"], "not_observed")
        self.assertEqual(t["expectations"]["status"], "fail")

    def test_per_slice_timer_override_in_a_group_file(self):
        groups = pm.validate_groups({"g": {"timer_driven": True, "slices": [
            "a", {"name": "b", "timer_driven": False}]}})
        self.assertTrue(pm.is_timer_driven(groups, "a"))
        self.assertFalse(pm.is_timer_driven(groups, "b"))


class BundleTests(unittest.TestCase):
    def make(self, root: Path, name: str, sha: str = "abc", binary: bytes | None = None,
             exe_name: str = "Plug") -> Path:
        bundle = root / name
        (bundle / "Contents" / "MacOS").mkdir(parents=True)
        (bundle / "Contents" / "Resources").mkdir(parents=True)
        (bundle / "Contents" / "MacOS" / exe_name).write_bytes(binary or b"\0" * 64)
        (bundle / "Contents" / "Resources" / "pulp-build-info.json").write_text(json.dumps({
            "product": {"name": "Plug"}, "pulp_sdk": {"version": "1.0.0"},
            "runtime_pins": {"pulp": {"source_git_sha": sha, "source_git_dirty": False}}}),
            encoding="utf-8")
        return bundle

    @unittest.skipUnless(sys.platform == "darwin", "Mach-O tools are macOS-only")
    def test_tracing_symbols_nm_and_strings_fallback(self):
        true_bin = Path("/usr/bin/true").read_bytes()
        with tempfile.TemporaryDirectory() as tmp:
            off = self.make(Path(tmp) / "off", "Plug.clap", binary=true_bin)
            self.assertEqual(rpc.tracing_symbols(off), 0)
            # A stripped traced binary has no perfetto symbols but keeps its strings.
            on = self.make(Path(tmp) / "on", "Plug.clap",
                           binary=true_bin + b"\0perfetto::TrackEvent\0")
            self.assertGreater(rpc.tracing_symbols(on), 0)
            self.assertIsNone(rpc.tracing_symbols(self.make(Path(tmp) / "x", "X.clap")))
            spec = rpc.parse_build_spec(f"{on},{off}")
            self.assertEqual(spec["trace"].parent.name, "on")
            self.assertEqual(spec["ship"].parent.name, "off")
            with self.assertRaises(pm.ConfigError):
                rpc.parse_build_spec(f"trace={off}")

    def test_bundle_executable_prefers_info_plist(self):
        with tempfile.TemporaryDirectory() as tmp:
            b = self.make(Path(tmp), "Plug.clap", exe_name="Real")
            (b / "Contents" / "MacOS" / "Aaa-sidecar").write_bytes(b"x")
            (b / "Contents" / "Info.plist").write_bytes(plistlib.dumps({"CFBundleExecutable": "Real"}))
            self.assertEqual(rpc.bundle_executable(b).name, "Real")
            (b / "Contents" / "Info.plist").unlink()
            self.assertIsNone(rpc.bundle_executable(b))  # two candidates, no plist: ambiguous

    def test_verify_pair_refuses_dirty_and_mismatched_refs(self):
        with tempfile.TemporaryDirectory() as tmp:
            on = rpc.bundle_facts(self.make(Path(tmp) / "on", "Plug.clap", sha="abc"))
            off = rpc.bundle_facts(self.make(Path(tmp) / "off", "Plug.clap", sha="abc"))
            self.assertEqual(rpc.verify_pair({"trace": on, "ship": off}, False), [])
            other = rpc.bundle_facts(self.make(Path(tmp) / "o2", "Plug.clap", sha="def"))
            self.assertTrue(rpc.verify_pair({"trace": on, "ship": other}, False))
            dirty = dict(off, sdk_ref={**off["sdk_ref"], "dirty": True})
            problems = rpc.verify_pair({"trace": on, "ship": dirty}, False)
            self.assertTrue(any("dirty" in p for p in problems))


class PrivacyAndHostTests(unittest.TestCase):
    def test_redact_replaces_home_everywhere(self):
        doc = pm.redact({"a": "/Users/someone/x", "b": ["/Users/someone"], "c": 3},
                        home="/Users/someone")
        self.assertEqual(doc, {"a": "~/x", "b": ["~"], "c": 3})

    def test_redact_hides_volume_names(self):
        doc = pm.redact({"p": "/Volumes/Workshop/Code/x/Plug.clap"}, home="/Users/someone")
        self.assertEqual(doc["p"], "/Volumes/<volume>/Code/x/Plug.clap")

    def test_parse_uptime(self):
        self.assertEqual(pm.parse_uptime(
            "20:41  up 3 days, 2 users, load averages: 13.78 17.04 16.46"), [13.78, 17.04, 16.46])
        self.assertIsNone(pm.parse_uptime("garbage"))

    def test_console_locked_fails_closed(self):
        class R:
            def __init__(self, out):
                self.stdout = out
        plist = (b'<?xml version="1.0"?><plist version="1.0"><dict><key>IOConsoleLocked</key>'
                 b'<false/></dict></plist>')
        self.assertFalse(rpc.console_locked(lambda *a, **k: R(plist)))
        self.assertTrue(rpc.console_locked(lambda *a, **k: R(b"not a plist")))

    def test_bench_sections_leave_out_wall_time(self):
        doc = pm.bench_sections("x", rounds({"ship.idle.cpu_ms": [1.0, 3.0],
                                             "ship.cold.instantiate_wall_ms": [5.0, 6.0]}))
        values = {k for s in doc["sections"] for k in s["values"]}
        self.assertEqual(values, {"ship.idle.cpu_ms"})
        self.assertEqual(doc["schema"], "pulp-bench-sections/1")


class ScenarioAndPlanTests(unittest.TestCase):
    def test_scenario_metrics_attribute_os_samples_to_steps(self):
        def s(phase, cpu, rss):
            return {"phase": phase, "cpu_ms": cpu, "rss_mib": rss, "footprint_mib": rss}
        samples = [s("script_started", 10, 100), s("cold_loading", 11, 100),
                   s("cold_loaded", 40, 120), s("cold_loaded", 45, 121),
                   s("cold_editor_opening", 46, 121), s("cold_editor_shown", 80, 150),
                   s("cold_editor_shown", 82, 150), s("cold_editor_closed", 83, 149),
                   s("warm_loading", 84, 149), s("warm_loaded", 90, 151),
                   s("scenario_done", 91, 151)]
        events = rpc.parse_journal("\n".join([
            "script_started t=1", "cold_loading t=2", "cold_loaded wall_ms=5.5 t=3",
            "cold_editor_opening t=4", "cold_editor_shown wall_ms=12.0 open=1 t=5",
            "cold_editor_closed t=6", "warm_loading t=7", "warm_loaded wall_ms=0.2 t=8"]))
        out = rpc.scenario_metrics(samples, events, editor=True)
        self.assertEqual(out["cold"]["instantiate_wall_ms"], 5.5)
        self.assertEqual(out["cold"]["load_cpu_ms"], 30.0)  # first loaded sample 40 - 10
        self.assertEqual(out["cold"]["after_load"]["rss_peak_mib"], 121)
        self.assertEqual(out["cold"]["editor_cpu_ms"], 37.0)  # last shown sample 82 - 45
        self.assertTrue(out["cold"]["editor_reported_open"])
        self.assertEqual(out["warm"]["load_cpu_ms"], 7.0)  # 90 - 83
        self.assertNotIn("editor_cpu_ms", out["warm"])

    def test_plan_interleaves_and_alternates_order(self):
        order = rpc.plan("aa", ["A", "A'"], {"A": ["ship", "trace"], "A'": ["ship", "trace"]},
                         2, True)
        self.assertEqual([(l, k) for _, l, k in order[:5]],
                         [("A", "ship"), ("A", "trace"), ("A'", "ship"), ("A'", "trace"),
                          ("empty", "empty")])
        self.assertEqual([(l, k) for _, l, k in order[5:10]],
                         [("A'", "trace"), ("A'", "ship"), ("A", "trace"), ("A", "ship"),
                          ("empty", "empty")])

    @unittest.skipUnless(sys.platform == "darwin", "proc_pid_rusage is macOS-only")
    def test_process_probe_reads_this_process(self):
        reading = rpc.ProcessProbe().read(os.getpid())
        self.assertIsNotNone(reading)
        self.assertGreater(reading["cpu_ms"], 0)
        self.assertGreater(reading["rss_mib"], 1)


class TraceProcessorTests(unittest.TestCase):
    def test_synthetic_trace_through_trace_processor(self):
        processor = rpc.resolve_processor("")
        if not processor:
            print("SKIP: trace_processor not installed (run `pulp trace fetch`)")
            return
        events = [
            {"ph": "X", "name": "clap_init", "cat": "lifecycle", "ts": 1000, "dur": 3000,
             "pid": 1, "tid": 2},
            {"ph": "X", "name": "editor_pump_listeners", "cat": "state", "ts": 1500,
             "dur": 1000, "pid": 1, "tid": 2},
            {"ph": "X", "name": "clap_activate", "cat": "lifecycle", "ts": 5000, "dur": 500,
             "pid": 1, "tid": 2},
            {"ph": "X", "name": "clap_init", "cat": "lifecycle", "ts": 9000, "dur": 800,
             "pid": 1, "tid": 2},
            {"ph": "X", "name": "clap_activate", "cat": "lifecycle", "ts": 10000, "dur": 200,
             "pid": 1, "tid": 2},
        ]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "synthetic.json"
            path.write_text(json.dumps({"traceEvents": events}), encoding="utf-8")
            exp = pm.load_expectations("clap", [], None, True, GROUPS)
            out = rpc.analyze_trace(path, GROUPS, exp, processor=processor,
                                    editor_measured=False, editor_reason="not requested",
                                    frame_span="plugin_editor_frame")
        self.assertEqual(out["status"], "ok")
        cold = out["scenarios"]["cold"]["slices"]
        self.assertEqual(cold["clap_init"]["count"], 1)
        self.assertEqual(cold["clap_init"]["total_wall_ms"], 3.0)
        self.assertEqual(cold["clap_init"]["self_wall_ms"], 2.0)  # minus its 1 ms child
        self.assertEqual(out["scenarios"]["warm"]["slices"]["clap_init"]["total_wall_ms"], 0.8)
        self.assertEqual(out["expectations"]["status"], "ok")
        self.assertEqual(out["frames"]["status"], "inconclusive")


class CliTests(unittest.TestCase):
    def run_cli(self, *args, env=None):
        return subprocess.run([sys.executable, str(CLI), *args], capture_output=True, text=True, encoding="utf-8",
                              env=env, timeout=120)

    def make_bundle(self, root: Path, name: str, sha: str) -> Path:
        bundle = root / name
        (bundle / "Contents" / "MacOS").mkdir(parents=True)
        (bundle / "Contents" / "Resources").mkdir(parents=True)
        (bundle / "Contents" / "MacOS" / "Plug").write_bytes(b"\0" * 64)
        (bundle / "Contents" / "Resources" / "pulp-build-info.json").write_text(json.dumps({
            "product": {"name": "Plug"},
            "pulp_sdk": {"version": "1.0.0"},
            "runtime_pins": {"pulp": {"source_git_sha": sha, "source_git_dirty": False}}}), encoding="utf-8")
        return bundle

    def test_help(self):
        r = self.run_cli("--help")
        self.assertEqual(r.returncode, 0)
        self.assertIn("--baseline", r.stdout)
        self.assertIn("--idle-seconds", r.stdout)

    def test_dry_run_plans_and_redacts_home(self):
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp).resolve()
            on = self.make_bundle(home / "on", "Plug.clap", "abc")
            off = self.make_bundle(home / "off", "Plug.clap", "abc")
            env = {**os.environ, "HOME": str(home)}
            r = self.run_cli("--build", f"trace={on},ship={off}", "--runs", "3", "--dry-run",
                             env=env)
            self.assertEqual(r.returncode, 0, r.stderr)
            doc = json.loads(r.stdout)
            self.assertEqual(doc["mode"], "aa")
            self.assertEqual(doc["launches"], 15)  # 3 rounds x (2 builds x 2 bundles + empty)
            self.assertLessEqual(doc["launch_cap_s"], 90)
            self.assertNotIn(str(home), r.stdout)
            self.assertTrue(doc["builds"]["A"]["trace"]["path"].startswith("~"))

    def test_dry_run_refuses_mismatched_sdk_refs(self):
        with tempfile.TemporaryDirectory() as tmp:
            on = self.make_bundle(Path(tmp) / "on", "Plug.clap", "abc")
            off = self.make_bundle(Path(tmp) / "off", "Plug.clap", "def")
            r = self.run_cli("--build", f"trace={on},ship={off}", "--dry-run")
            self.assertEqual(r.returncode, 1)
            self.assertIn("refusing the ON/OFF pair", r.stderr)

    def test_dry_run_refuses_au(self):
        with tempfile.TemporaryDirectory() as tmp:
            au = self.make_bundle(Path(tmp), "Plug.component", "abc")
            r = self.run_cli("--build", f"ship={au}", "--dry-run")
            self.assertEqual(r.returncode, 1)
            self.assertIn("never installs", r.stderr)

    def test_idle_window_cannot_push_the_cap_past_90s(self):
        r = self.run_cli("--build", "x", "--idle-seconds", "31", "--dry-run")
        self.assertEqual(r.returncode, 1)  # a usage error is a FAIL, never SKIP (2)
        self.assertIn("at most 90 s", r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=1)
