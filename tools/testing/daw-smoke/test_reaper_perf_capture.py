#!/usr/bin/env python3
"""reaper_perf_capture.py / perf_metrics.py: metric extraction, the A/A floor,
quality invariants, SDK-ref pairing, privacy, and the CLI's --help / dry run.

No REAPER is launched. The trace_processor test feeds a synthetic Chrome-JSON
trace through the real pinned binary when it is installed and says SKIP
otherwise; every other test is pure Python.
"""
from __future__ import annotations

import argparse
import copy
import itertools
import json
import math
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
    BASE = {"ship.idle.cpu_ms": [100.0, 104.0, 98.0, 101.0, 99.0,
                                 102.0, 100.5, 97.5, 103.0, 99.5],
            "trace.cold.slice.clap_init.count": [1.0] * 10,
            "trace.cold.slice.clap_init.total_ms": [3.0, 3.2, 2.9, 3.1, 3.0,
                                                    3.05, 2.95, 3.15, 2.85, 3.0],
            "ship.cold.instantiate_wall_ms": [5.0, 9.0, 4.0, 6.0, 5.5, 5.2, 6.1, 4.8, 7.0, 5.0]}

    @staticmethod
    def plus(values, delta):
        return [v + delta for v in values]

    def test_aa_pair_is_not_flagged(self):
        # Negative control, half one: the same build against itself.
        a = rounds(self.BASE)
        a2 = rounds({k: vals if k.endswith(".count") else
                     [v * (1 + 0.005 * (i % 2)) for i, v in enumerate(vals)]
                     for k, vals in self.BASE.items()})
        result = pm.compare(a, a2, mode="aa")
        self.assertEqual(result["flagged"], [])
        self.assertEqual(result["verdict"], "within_noise")
        m = result["metrics"]["ship.idle.cpu_ms"]
        # The floor is read from the baseline only.
        sigma = pm.robust_sigma(self.BASE["ship.idle.cpu_ms"], 0.001)
        self.assertAlmostEqual(m["standard_error"], 1.2533 * sigma * (2 / 10) ** 0.5)
        self.assertIn("p_adjusted", m)
        self.assertEqual(m["rule"], "permutation test of the Hodges-Lehmann median difference")

    def test_injected_regression_above_floor_is_flagged(self):
        # Negative control, half two: +30 ms idle CPU against a baseline sigma of ~3 ms.
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.idle.cpu_ms": self.plus(self.BASE["ship.idle.cpu_ms"], 30.0)})
        result = pm.compare(base, cand)
        self.assertIn("ship.idle.cpu_ms", result["regressions"])
        self.assertEqual(result["verdict"], "regression")
        m = result["metrics"]["ship.idle.cpu_ms"]
        self.assertGreater(abs(m["delta"]), m["noise_floor"])

    def test_noisy_candidate_cannot_widen_the_floor(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.idle.cpu_ms": [180.0, 120.0, 135.0, 300.0, 125.0, 150.0, 140.0, 210.0, 128.0, 160.0]})
        result = pm.compare(base, cand)
        self.assertIn("ship.idle.cpu_ms", result["regressions"])

    def test_event_driven_count_change_flags(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "trace.cold.slice.clap_init.count": [2.0] * 10})
        self.assertIn("trace.cold.slice.clap_init.count", pm.compare(base, cand)["flagged"])

    def test_wall_time_never_decides(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.cold.instantiate_wall_ms": [500.0] * 10})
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

    def test_non_count_metrics_need_five_runs_counts_need_three(self):
        # N2: a timing at N=3 or 4 is blind (+5 sigma caught ~31% of the time).
        for n in (3, 4):
            base = [{"ship.idle.cpu_ms": 100.0 + i, "trace.frames.count": 60.0}
                    for i in range(n)]
            cand = [{"ship.idle.cpu_ms": 100.0 + i, "trace.frames.count": 60.0}
                    for i in range(n)]
            result = pm.compare(base, cand)
            self.assertEqual(result["insufficient_runs"], ["ship.idle.cpu_ms"])
            self.assertEqual(result["metrics"]["trace.frames.count"]["status"], "compared")
            self.assertEqual(result["verdict"], "inconclusive")

    def test_one_sided_deciding_metric_is_inconclusive(self):
        base = rounds(self.BASE)
        cand = rounds({k: v for k, v in self.BASE.items() if k != "ship.idle.cpu_ms"})
        result = pm.compare(base, cand)
        self.assertEqual(result["one_sided"], ["ship.idle.cpu_ms"])
        self.assertEqual(result["verdict"], "inconclusive")

    def test_counts_absent_on_both_sides_do_not_decide(self):
        base = rounds({**self.BASE, "trace.session.slice.vst3_initialize.count": [0.0] * 10})
        result = pm.compare(base, base)
        entry = result["metrics"]["trace.session.slice.vst3_initialize.count"]
        self.assertEqual(entry["status"], "absent_both")
        self.assertFalse(entry["decides"])

    def test_decide_globs_narrow_the_deciding_set(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.idle.cpu_ms": self.plus(self.BASE["ship.idle.cpu_ms"], 30.0)})
        result = pm.compare(base, cand, decide=["trace.*"])
        self.assertFalse(result["metrics"]["ship.idle.cpu_ms"]["decides"])
        self.assertEqual(result["regressions"], [])

    def test_improvement_is_reported_not_a_regression(self):
        base = rounds(self.BASE)
        cand = rounds({**self.BASE, "ship.idle.cpu_ms": self.plus(self.BASE["ship.idle.cpu_ms"], -40.0)})
        result = pm.compare(base, cand)
        self.assertEqual(result["metrics"]["ship.idle.cpu_ms"]["direction"], "improvement")
        self.assertEqual(result["verdict"], "changed")


class TiesTests(unittest.TestCase):
    """N1: ties must not collapse sigma."""

    def test_robust_sigma_floors_ties_by_range_and_resolution(self):
        tied = [60.0, 60.0, 60.0, 61.0, 60.0]
        self.assertEqual(pm.mad_sigma(tied), 0.0)
        self.assertGreater(pm.robust_sigma(tied, 0.0), 0.4)  # range / d2(5)
        self.assertEqual(pm.robust_sigma([5.0] * 5, 0.001), 0.001)
        # range / d2 stands in only when MAD is 0: one outlier does not widen sigma.
        spread = [10.0, 11.0, 10.5, 9.5, 10.2, 9.8, 10.1, 10.4, 9.9, 60.0]
        self.assertAlmostEqual(pm.robust_sigma(spread, 0.0), pm.mad_sigma(spread))

    def test_tied_rss_at_three_runs_is_not_a_regression(self):
        # The reviewed case: 2 of 3 baseline RSS values tie, +0.64 MiB read as a
        # regression. At N=3 a memory metric is now insufficient (inconclusive).
        b = [{"ship.idle.rss_steady_mib": v} for v in (198.0, 198.0, 198.64)]
        c = [{"ship.idle.rss_steady_mib": v} for v in (198.64, 198.64, 198.0)]
        result = pm.compare(b, c)
        self.assertNotEqual(result["verdict"], "regression")
        self.assertEqual(result["insufficient_runs"], ["ship.idle.rss_steady_mib"])

    def test_tied_memory_aa_rate_at_n10(self):
        # Seeded: RSS that lands on one of three pages, no real change, N=10.
        rng = random.Random(23)
        page = pm.PAGE_MIB
        flags = 0
        for _ in range(400):
            b = [{"ship.idle.rss_steady_mib": 198.0 + page * rng.choice((0, 0, 0, 1, 2))}
                 for _ in range(10)]
            c = [{"ship.idle.rss_steady_mib": 198.0 + page * rng.choice((0, 0, 0, 1, 2))}
                 for _ in range(10)]
            flags += bool(pm.compare(b, c)["flagged_raw"])
        self.assertLessEqual(flags / 400, 0.05 + 0.04)

    def test_frame_count_60_61_aa_rate(self):
        # Seeded: frame count 60, 61 with p=0.3, no real change, N=10.
        rng = random.Random(21)
        flags = 0
        for _ in range(400):
            b = [{"trace.frames.count": 61.0 if rng.random() < 0.3 else 60.0} for _ in range(10)]
            c = [{"trace.frames.count": 61.0 if rng.random() < 0.3 else 60.0} for _ in range(10)]
            flags += bool(pm.compare(b, c)["flagged"])
        self.assertLessEqual(flags / 400, 0.05 + 0.02)

    def test_one_sigma_quantized_aa_rate(self):
        # Seeded: data quantized to 1 sigma (most runs tie), N=10.
        rng = random.Random(22)
        flags = 0
        for _ in range(400):
            b = [{"m.total_ms": float(round(rng.gauss(0, 1)))} for _ in range(10)]
            c = [{"m.total_ms": float(round(rng.gauss(0, 1)))} for _ in range(10)]
            flags += bool(pm.compare(b, c)["flagged_raw"])
        self.assertLessEqual(flags / 400, 0.05 + 0.04)


class StatisticalTests(unittest.TestCase):
    """Seeded simulations of the comparison rule on Gaussian noise. The rates
    asserted here are the ones the docs and the tool's caveat state."""
    N, TRIALS = 10, 400

    def rate(self, shift: float, seed: int, key: str = "flagged") -> float:
        rng = random.Random(seed)
        hits = 0
        for _ in range(self.TRIALS):
            b = [{"m.total_ms": 10.0 + rng.gauss(0, 1)} for _ in range(self.N)]
            c = [{"m.total_ms": 10.0 + shift + rng.gauss(0, 1)} for _ in range(self.N)]
            hits += bool(pm.compare(b, c)[key])
        return hits / self.TRIALS

    def test_two_sigma_shift_is_detected_at_n10(self):
        # Measured about 0.80 on one metric at alpha 0.05; assert >= 0.70.
        self.assertGreaterEqual(self.rate(2.0, seed=11), 0.70)

    def test_aa_false_flag_rate_at_n10(self):
        # Calibrated alpha 0.05; assert <= 0.09 over 400 seeded trials.
        self.assertLessEqual(self.rate(0.0, seed=12), 0.09)

    def test_family_wise_false_regression_rate_with_38_metrics(self):
        # N3: 38 unchanged metrics at N=10. Holm keeps the family-wise false
        # regression rate at alpha; uncorrected it was 66% at alpha 0.05.
        rng = random.Random(13)
        false_regressions = 0
        trials = 200
        for _ in range(trials):
            b = [{f"m{j}.total_ms": rng.gauss(0, 1) for j in range(38)} for _ in range(10)]
            c = [{f"m{j}.total_ms": rng.gauss(0, 1) for j in range(38)} for _ in range(10)]
            false_regressions += pm.compare(b, c, alpha=0.05)["verdict"] == "regression"
        self.assertLessEqual(false_regressions / trials, 0.05 + 0.04)

    def test_holm_adjustment(self):
        adj = pm.holm({"a": 0.01, "b": 0.02, "c": 0.04})
        self.assertAlmostEqual(adj["a"], 0.03)
        self.assertAlmostEqual(adj["b"], 0.04)
        self.assertAlmostEqual(adj["c"], 0.04)

    def tail_case(self, worse):
        rng = random.Random(14)
        b = [{"ship.idle.cpu_ms": 5000.0 + rng.gauss(0, 100)} for _ in range(10)]
        c = [{"ship.idle.cpu_ms": 5000.0 + rng.gauss(0, 100)} for _ in range(10)]
        for i in worse:
            c[i]["ship.idle.cpu_ms"] *= 1.8
        return pm.compare(b, c)

    def test_tail_growth_six_of_ten_runs_plus_80_percent(self):
        # N4: six candidate runs are 80% worse; the tail family flags it.
        result = self.tail_case((0, 2, 4, 5, 7, 8))
        self.assertIn("ship.idle.cpu_ms", result["tail_growth"])
        self.assertNotEqual(result["verdict"], "within_noise")

    def test_three_of_ten_tail_is_reported_at_its_distribution_free_limit(self):
        # Three tail runs out of 10 + 10: under relabelling all three land in
        # the candidate with probability C(10,3)/C(20,3) = 0.105, so no
        # exchangeable test can flag it. It is reported, not hidden.
        result = self.tail_case((2, 5, 8))
        m = result["metrics"]["ship.idle.cpu_ms"]
        self.assertEqual(m["tail_runs"], 3)
        self.assertGreaterEqual(m["tail_p_value"], 0.09)

    def test_spread_growth_raises_the_verdict(self):
        rng = random.Random(15)
        b = [{"m.total_ms": 10.0 + rng.gauss(0, 1)} for _ in range(10)]
        c = [{"m.total_ms": 10.0 + rng.gauss(0, 8)} for _ in range(10)]
        result = pm.compare(b, c)
        self.assertIn("m.total_ms", result["spread_growth"])
        self.assertIn(result["verdict"], ("inconclusive", "regression", "changed"))
        self.assertNotEqual(result["verdict"], "within_noise")

    def test_tail_and_spread_aa_rates_are_low(self):
        rng = random.Random(16)
        hits = 0
        for _ in range(400):
            b = [{"m.total_ms": rng.gauss(0, 1)} for _ in range(10)]
            c = [{"m.total_ms": rng.gauss(0, 1)} for _ in range(10)]
            r = pm.compare(b, c)
            hits += bool(r["tail_growth"] or r["spread_growth"])
        self.assertLessEqual(hits / 400, 0.10 + 0.04)

    def test_aa_mode_tolerates_its_expected_false_flags(self):
        limit = rpc.aa_flag_limit(40, 0.05)
        self.assertGreaterEqual(limit, 2)
        self.assertLess(limit, 10)


class PresenceTests(unittest.TestCase):
    """N5: presence changes need a stable present side and respect scoping."""
    KEY = "trace.session.slice.yoga_build.count"

    def run_(self, b_counts, c_counts, **kw):
        b = [{self.KEY: v, "x.total_ms": 1.0 + i * 0.01} for i, v in enumerate(b_counts)]
        c = [{self.KEY: v, "x.total_ms": 1.0 + i * 0.01} for i, v in enumerate(c_counts)]
        return pm.compare(b, c, **kw)

    def test_vanished_from_a_majority_is_a_fail(self):
        r = self.run_([60.0] * 10, [0.0] * 10)
        self.assertEqual(r["verdict"], "fail")
        self.assertEqual(r["presence_changed"], [self.KEY])

    def test_vanished_from_a_one_of_ten_slice_is_inconclusive(self):
        r = self.run_([60.0] + [0.0] * 9, [0.0] * 10)
        self.assertEqual(r["presence_changed"], [])
        self.assertEqual(r["presence_inconclusive"], [self.KEY])
        self.assertEqual(r["verdict"], "inconclusive")

    def test_appeared_is_inconclusive_unless_expected(self):
        r = self.run_([0.0] * 10, [60.0] * 10)
        self.assertEqual(r["verdict"], "inconclusive")
        r = self.run_([0.0] * 10, [60.0] * 10, expected_slices=["yoga_build"])
        self.assertEqual(r["verdict"], "fail")

    def test_allow_list_and_decide_scope_presence(self):
        r = self.run_([60.0] * 10, [0.0] * 10, allow_presence_change=["trace.*.slice.*"])
        self.assertNotEqual(r["verdict"], "fail")
        self.assertFalse(r["metrics"][self.KEY]["decides"])
        r = self.run_([60.0] * 10, [0.0] * 10, decide=["x.*"])
        self.assertNotEqual(r["verdict"], "fail")


class QualitySliceProtectionTests(unittest.TestCase):
    """X1: the allow-list never waives quality or expected slices."""

    def rounds_(self, present: bool):
        out = []
        for i in range(10):
            r = {"ship.idle.cpu_ms": 100.0 + i * 0.1, "trace.frames.count": 60.0}
            for name in ("editor_attach_begin", "view_repaint_request", "gpu_present",
                         "editor_first_frame"):
                r[f"trace.session.slice.{name}.count"] = 60.0 if present else 0.0
            out.append(r)
        return out

    def test_dropping_first_frame_repaint_and_present_is_never_within_noise(self):
        recipe = pm.GATE_RECIPES["row10-editor-ab"]
        base, cand = self.rounds_(True), self.rounds_(False)
        result = pm.compare(base, cand, alpha=recipe["alpha"], decide=recipe["decide"],
                            allow_presence_change=recipe["allow_presence_change"],
                            expected_slices=recipe["expect"],
                            protected_slices=["plugin_editor_frame"])
        self.assertEqual(result["verdict"], "fail")
        self.assertIn("trace.session.slice.editor_attach_begin.count", result["presence_changed"])
        # A Pulp-UI-only diagnostic is no longer expected, so the recipe's
        # allow-list may waive it.
        self.assertFalse(result["metrics"]["trace.session.slice.editor_first_frame.count"]
                         ["decides"])
        self.assertIn("trace.session.slice.gpu_present.count", result["presence_changed"])
        # Not expected but a quality slice: not measured on one side.
        self.assertIn("trace.session.slice.view_repaint_request.count",
                      result["presence_inconclusive"])
        quality = pm.quality_report(GROUPS, {"baseline": base, "candidate": cand}, result,
                                    editor_requested=True)
        self.assertNotEqual(quality["ok"], True)

    def test_a_custom_repaint_slice_is_protected_and_checked(self):
        # --repaint-slice: the quality check and the protection follow the
        # named slice, even when the allow-list covers every slice.
        key = "trace.session.slice.ui_repaint.count"
        old = "trace.session.slice.view_repaint_request.count"
        base = [{key: 30.0, old: 10.0, "x.total_ms": 1.0 + i * 0.01}
                for i in range(10)]
        cand = [{key: 0.0, old: 0.0, "x.total_ms": 1.0 + i * 0.01}
                for i in range(10)]
        result = pm.compare(base, cand, allow_presence_change=["trace.*.slice.*"],
                            protected_slices=["ui_repaint"])
        self.assertIn(key, result["presence_inconclusive"])
        self.assertEqual(result["verdict"], "inconclusive")
        rounds_ = [{"trace.frames.count": 60.0, key: 0.0}] * 3
        self.assertIsNone(pm.quality_report(GROUPS, {"A": rounds_}, None, editor_requested=True,
                                            repaint_slice="ui_repaint")["ok"])
        rounds_ = [{"trace.frames.count": 60.0, key: 30.0}] * 3
        self.assertTrue(pm.quality_report(GROUPS, {"A": rounds_}, None, editor_requested=True,
                                          repaint_slice="ui_repaint")["ok"])
        selected = pm.quality_report(
            GROUPS,
            {"baseline": [{key: 30.0, old: 10.0}] * 3,
             "candidate": [{key: 30.0, old: 0.0}] * 3},
            pm.compare(
                [{key: 30.0, old: 10.0}] * 3, [{key: 30.0, old: 0.0}] * 3,
                allow_presence_change=["trace.*.slice.*"],
                protected_slices=["ui_repaint"], repaint_slice="ui_repaint"),
            editor_requested=False, repaint_slice="ui_repaint")
        self.assertTrue(selected["ok"])

    def test_zero_repaints_with_the_editor_up_is_not_measured(self):
        rounds_ = [{"trace.frames.count": 60.0,
                    "trace.session.slice.view_repaint_request.count": 0.0}] * 3
        report = pm.quality_report(GROUPS, {"A": rounds_}, None, editor_requested=True)
        self.assertIsNone(report["ok"])


class IntervalTests(unittest.TestCase):
    """Instant-pair intervals: editor_attach_begin -> editor_first_present."""
    IV = "editor_open_to_first_present"

    @staticmethod
    def instant(name, ts):
        return (name, ts, 0, 0)

    def run_rows(self, open_ms_cold=12.0, open_ms_warm=4.0, drop_end=False):
        # Cold instance, its editor, then the warm instance and its editor.
        rows = [slice_row("clap_init", 1_000_000, 1.0),
                self.instant("editor_attach_begin", 2_000_000)]
        rows.append(self.instant("editor_first_present", 2_000_000 + int(open_ms_cold * 1e6)))
        rows += [slice_row("clap_init", 50_000_000, 0.5),
                 self.instant("editor_attach_begin", 60_000_000)]
        if not drop_end:
            rows.append(self.instant("editor_first_present", 60_000_000 + int(open_ms_warm * 1e6)))
        return rows

    def test_pair_intervals_happy_path_and_missing_end(self):
        pairs, unmatched = pm.pair_intervals([10, 100], [15, 130, 140])
        self.assertEqual(pairs, [(10, 15), (100, 130)])
        self.assertEqual(unmatched, [])
        # An end that only arrives after the NEXT start does not close the first.
        pairs, unmatched = pm.pair_intervals([10, 20], [25])
        self.assertEqual(pairs, [(20, 25)])
        self.assertEqual(unmatched, [10])

    def test_cold_and_warm_intervals(self):
        t = pm.aggregate_trace(GROUPS, self.run_rows(), [], {}, editor_measured=True)
        cold = t["scenarios"]["cold"]["intervals"][self.IV]
        warm = t["scenarios"]["warm"]["intervals"][self.IV]
        self.assertEqual((cold["status"], cold["count"], cold["total_wall_ms"]), ("ok", 1, 12.0))
        self.assertEqual((warm["status"], warm["count"], warm["total_wall_ms"]), ("ok", 1, 4.0))
        flat = pm.flatten_round(None, {"status": "ok", "trace": {**t, "status": "ok"}})
        self.assertEqual(flat[f"trace.cold.interval.{self.IV}.total_ms"], 12.0)
        self.assertEqual(flat[f"trace.warm.interval.{self.IV}.total_ms"], 4.0)

    def test_multiple_attaches_in_one_scenario(self):
        rows = self.run_rows()
        # A second attach in the cold scenario before the warm instance.
        rows += [self.instant("editor_attach_begin", 30_000_000),
                 self.instant("editor_first_present", 33_000_000)]
        t = pm.aggregate_trace(GROUPS, rows, [], {}, editor_measured=True)
        cold = t["scenarios"]["cold"]["intervals"][self.IV]
        self.assertEqual(cold["count"], 2)
        self.assertEqual(cold["total_wall_ms"], 15.0)
        self.assertEqual(cold["max_wall_ms"], 12.0)

    def test_missing_end_is_not_measured_never_zero(self):
        t = pm.aggregate_trace(GROUPS, self.run_rows(drop_end=True), [], {}, editor_measured=True)
        warm = t["scenarios"]["warm"]["intervals"][self.IV]
        self.assertEqual(warm["status"], "inconclusive")
        self.assertIsNone(warm["total_wall_ms"])
        flat = pm.flatten_round(None, {"status": "ok", "trace": {**t, "status": "ok"}})
        self.assertNotIn(f"trace.warm.interval.{self.IV}.total_ms", flat)
        run = {"kind": "trace", "status": "ok", "reasons": [],
               "editor": {"status": "ok", "reason": ""},
               "trace": {**t, "status": "ok",
                         "required_intervals": {"cold": [self.IV], "warm": [self.IV]}},
               "scenarios": {}}
        rpc.classify_run(run, editor_requested=True)
        self.assertEqual(run["status"], "inconclusive")

    def test_duration_span_cannot_supply_an_instant_endpoint(self):
        rows = self.run_rows()
        rows.insert(2, ("editor_first_present", 2_000_000 + 5_000_000, 100, 100))
        t = pm.aggregate_trace(GROUPS, rows, [], {}, editor_measured=True)
        self.assertEqual(t["scenarios"]["cold"]["intervals"][self.IV]["count"], 1)
        rows = self.run_rows(drop_end=True)
        rows.append(("editor_first_present", 70_000_000, 100, 100))
        t = pm.aggregate_trace(GROUPS, rows, [], {}, editor_measured=True)
        self.assertEqual(t["scenarios"]["warm"]["intervals"][self.IV]["status"],
                         "inconclusive")

    def test_interval_is_inconclusive_when_the_editor_was_not_measured(self):
        t = pm.aggregate_trace(GROUPS, self.run_rows(), [], {}, editor_measured=False,
                               editor_reason="display locked")
        self.assertEqual(t["scenarios"]["cold"]["intervals"][self.IV]["status"], "inconclusive")

    def test_candidate_interval_regression_is_flagged(self):
        rng = random.Random(61)
        key = f"trace.cold.interval.{self.IV}.total_ms"
        base = [{key: 12.0 + rng.gauss(0, 0.3)} for _ in range(10)]
        cand = [{key: 18.0 + rng.gauss(0, 0.3)} for _ in range(10)]
        recipe = pm.GATE_RECIPES["row10-editor-ab"]
        result = pm.compare(base, cand, alpha=recipe["alpha"], decide=[key])
        self.assertIn(key, result["regressions"])
        self.assertEqual(result["verdict"], "regression")

    def test_an_interval_measured_on_one_side_or_never_is_inconclusive(self):
        key = f"trace.warm.interval.{self.IV}.total_ms"
        base = [{key: 4.0 + i * 0.01, "x.total_ms": 1.0} for i in range(10)]
        cand = [{"x.total_ms": 1.0} for _ in range(10)]
        self.assertEqual(pm.compare(base, cand, decide=[key])["verdict"], "inconclusive")
        result = pm.compare(cand, cand, decide=[key, "x.total_ms"])
        self.assertEqual(result["missing_decide"], [key])
        self.assertEqual(result["verdict"], "inconclusive")

    def test_cli_interval_option(self):
        groups = pm.load_groups(None, intervals=["load_to_ready:plugin_load->plugin_ready"])
        self.assertEqual(groups["intervals"]["intervals"][0]["start"], "plugin_load")
        self.assertIn("'plugin_load'", pm.build_query(groups))
        with self.assertRaises(pm.ConfigError):
            pm.load_groups(None, intervals=["no-arrow:a-b"])
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "groups.json"
            path.write_text(json.dumps({"custom": {"intervals": None}}), encoding="utf-8")
            with self.assertRaises(pm.ConfigError):
                pm.load_groups(str(path))

    def test_instant_events_through_trace_processor(self):
        processor = rpc.resolve_processor("")
        if not processor:
            self.skipTest("trace_processor not installed (pulp trace fetch)")
        events = [{"ph": "X", "name": "clap_init", "cat": "lifecycle", "ts": 1000, "dur": 1000,
                   "pid": 1, "tid": 1},
                  {"ph": "i", "s": "t", "name": "editor_attach_begin", "cat": "render",
                   "ts": 2000, "pid": 1, "tid": 1},
                  {"ph": "i", "s": "t", "name": "editor_first_present", "cat": "render",
                   "ts": 14000, "pid": 1, "tid": 1},
                  {"ph": "X", "name": "clap_init", "cat": "lifecycle", "ts": 50000, "dur": 500,
                   "pid": 1, "tid": 1},
                  {"ph": "i", "s": "t", "name": "editor_attach_begin", "cat": "render",
                   "ts": 60000, "pid": 1, "tid": 1},
                  {"ph": "i", "s": "t", "name": "editor_first_present", "cat": "render",
                   "ts": 64000, "pid": 1, "tid": 1}]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "instants.json"
            path.write_text(json.dumps({"traceEvents": events}), encoding="utf-8")
            exp = pm.load_expectations("", ["editor_attach_begin", "editor_first_present"],
                                       None, False, GROUPS)
            out = rpc.analyze_trace(path, GROUPS, exp, processor=processor,
                                    editor_measured=True, editor_reason="",
                                    frame_span="plugin_editor_frame")
        self.assertEqual(out["status"], "ok")
        self.assertEqual(out["expectations"]["status"], "ok")
        self.assertEqual(out["scenarios"]["cold"]["intervals"][self.IV]["total_wall_ms"], 12.0)
        self.assertEqual(out["scenarios"]["warm"]["intervals"][self.IV]["total_wall_ms"], 4.0)


class ResolutionTests(unittest.TestCase):
    """X2: alpha/m below what the permutation test can resolve is inconclusive."""

    def build(self, m, shift):
        rng = random.Random(31)
        b = [{f"m{j:03d}.total_ms": rng.gauss(0, 1) for j in range(m)} for _ in range(10)]
        c = [{f"m{j:03d}.total_ms": rng.gauss(0, 1) for j in range(m)} for _ in range(10)]
        for r in c:
            r["m000.total_ms"] += shift
        return b, c

    def test_120_metrics_with_a_starved_permutation_budget_is_inconclusive(self):
        b, c = self.build(120, 50.0)
        result = pm.compare(b, c, alpha=0.01, permutation_max=1000)
        self.assertEqual(len(result["unresolvable"]), 120)
        self.assertEqual(result["verdict"], "inconclusive")
        self.assertTrue(result["reasons"])

    def test_120_metrics_sized_budget_resolves_and_detects(self):
        b, c = self.build(120, 50.0)
        result = pm.compare(b, c, alpha=0.01)
        self.assertEqual(result["unresolvable"], [])
        self.assertGreaterEqual(result["relabellings"], 2 * 120 / 0.01)
        self.assertIn("m000.total_ms", result["regressions"])

    def test_five_runs_cannot_resolve_the_gate_alpha(self):
        # 5 + 5 runs: exact enumeration of 252 relabellings. |HL| is symmetric
        # under swapping equal-sized groups, so the smallest attainable p is
        # 2/252, which cannot resolve alpha/m = 0.01/7. The gate needs 10 runs.
        rng = random.Random(32)
        b = [{f"m{j}.total_ms": rng.gauss(0, 1) for j in range(7)} for _ in range(5)]
        c = [{f"m{j}.total_ms": rng.gauss(0, 1) for j in range(7)} for _ in range(5)]
        result = pm.compare(b, c, alpha=0.01)
        self.assertEqual(result["verdict"], "inconclusive")
        self.assertEqual(len(result["unresolvable"]), 7)


class ExactResolutionTests(unittest.TestCase):
    """13194-r3-f1: the reported resolution is the true smallest attainable p."""

    @staticmethod
    def separated(nb, nc, m, gap=100.0):
        rng = random.Random(51)
        b = [{f"m{j}.total_ms": 10.0 + rng.gauss(0, 1) for j in range(m)} for _ in range(nb)]
        c = [{f"m{j}.total_ms": 10.0 + rng.gauss(0, 1) for j in range(m)} for _ in range(nc)]
        for r in c:
            r["m0.total_ms"] += gap
        return b, c

    def test_six_plus_six_separated_regression_is_never_within_noise(self):
        # 6 + 6 runs: 924 relabellings, smallest attainable p = 2/924 = 0.00216.
        # With 5-9 deciding metrics at alpha 0.01, Holm can never flag it, so
        # the run must be inconclusive (unresolvable), never within_noise.
        for m in (5, 7, 9):
            b, c = self.separated(6, 6, m)
            result = pm.compare(b, c, alpha=0.01)
            self.assertNotEqual(result["verdict"], "within_noise", m)
            self.assertEqual(result["verdict"], "inconclusive", m)
            self.assertIn("m0.total_ms", result["unresolvable"])
            self.assertTrue(result["reasons"])
            self.assertAlmostEqual(result["metrics"]["m0.total_ms"]["p_resolution"], 2 / 924)

    def test_resolvable_equal_n_case_still_flags_a_gross_regression(self):
        # 6 + 6 with 2 metrics: alpha/m = 0.005 >= 2/924, so it is resolvable.
        # (With 4, alpha/m = 0.0025 sits so close to 2/924 that a metric whose
        # data ties its most extreme relabelling three ways is honestly
        # unresolvable; the true resolution is per metric and per data set.)
        b, c = self.separated(6, 6, 2)
        result = pm.compare(b, c, alpha=0.01)
        self.assertEqual(result["unresolvable"], [])
        self.assertIn("m0.total_ms", result["regressions"])
        self.assertEqual(result["verdict"], "regression")

    def test_reported_resolution_is_the_minimum_returned_p(self):
        # Property: for random sizes the exact branch's resolution equals the
        # smallest p permutation_p returns over every relabelling of the data.
        rng = random.Random(52)
        stats = [("shift", pm._shift_stat), ("spread", pm._spread_stat(0.001)),
                 ("tail", pm._tail_stat(0.001))]
        for _ in range(12):
            nb, nc = rng.randint(2, 5), rng.randint(2, 5)
            pooled = [round(rng.gauss(0, 1), 1) for _ in range(nb + nc)]  # ties included
            for label, stat in stats:
                ps = []
                reported = None
                for idx in itertools.combinations(range(nb + nc), nb):
                    chosen = set(idx)
                    b = [pooled[i] for i in idx]
                    c = [pooled[i] for i in range(nb + nc) if i not in chosen]
                    out = pm.permutation_p(b, c, stat, draws=999, seed=1)
                    self.assertEqual(out["method"], "exact")
                    ps.append(out["p"])
                    reported = out["resolution"] if reported is None else reported
                    self.assertAlmostEqual(out["resolution"], reported)
                self.assertAlmostEqual(min(ps), reported, msg=f"{label} nb={nb} nc={nc}")

    def test_monte_carlo_floor_is_one_over_draws_plus_one(self):
        rng = random.Random(53)
        b = [rng.gauss(0, 1) for _ in range(10)]
        c = [100 + rng.gauss(0, 1) for _ in range(10)]
        out = pm.permutation_p(b, c, pm._shift_stat, draws=999, seed=1)
        self.assertEqual(out["method"], "monte-carlo")
        self.assertAlmostEqual(out["resolution"], 1 / 1000)
        self.assertAlmostEqual(out["p"], 1 / 1000)


class HeavyTailTests(unittest.TestCase):
    """X3: the gate recipe on non-Gaussian noise, N=10, seeded. Rates measured
    over 1,000 trials are in docs/guides/daw-smoke.md; these 100-trial runs
    assert them with tolerance."""
    TRIALS = 100
    RECIPE = pm.GATE_RECIPES["row10-editor-ab"]
    NAMES = [d for d in RECIPE["decide"] if not d.endswith(".count")]

    @staticmethod
    def noise(kind, rng):
        if kind == "t3":
            z = rng.gauss(0, 1)
            return z / math.sqrt(sum(rng.gauss(0, 1) ** 2 for _ in range(3)) / 3)
        if kind == "lognormal":
            return math.exp(rng.gauss(0, 1))
        if kind == "outlier10":
            return rng.gauss(0, 1) + (10.0 if rng.random() < 0.1 else 0.0)
        return rng.gauss(0, 1)

    def rates(self, kind, shift_sigma, seed):
        rng = random.Random(seed)
        scale = pm.mad_sigma([self.noise(kind, random.Random(99)) for _ in range(1)] +
                             [self.noise(kind, rng) for _ in range(20000)])
        verdicts, detected = [], 0
        for _ in range(self.TRIALS):
            b = [{n: 100 + self.noise(kind, rng) for n in self.NAMES} for _ in range(10)]
            c = [{n: 100 + self.noise(kind, rng) for n in self.NAMES} for _ in range(10)]
            for r in c:
                r[self.NAMES[0]] += shift_sigma * scale
            result = pm.compare(b, c, alpha=self.RECIPE["alpha"], decide=self.RECIPE["decide"])
            verdicts.append(result["verdict"])
            detected += self.NAMES[0] in result["regressions"]
        n = len(verdicts)
        return verdicts.count("regression") / n, verdicts.count("inconclusive") / n, detected / n

    def check(self, kind, min_power):
        false_regression, inconclusive, _ = self.rates(kind, 0.0, seed=41)
        self.assertLessEqual(false_regression, self.RECIPE["alpha"] + 0.03)
        self.assertLessEqual(inconclusive, 0.10)
        _, _, power = self.rates(kind, 3.0, seed=42)
        self.assertGreaterEqual(power, min_power)

    def test_gaussian(self):
        self.check("gaussian", 0.80)   # measured 0.95

    def test_t3(self):
        self.check("t3", 0.55)         # measured 0.73

    def test_lognormal(self):
        self.check("lognormal", 0.30)  # measured 0.47

    def test_ten_percent_outlier_runs(self):
        self.check("outlier10", 0.20)  # measured 0.36


class RecipeTests(unittest.TestCase):
    def test_row10_recipe_is_pinned(self):
        recipe = pm.GATE_RECIPES["row10-editor-ab"]
        self.assertEqual(recipe["alpha"], 0.01)
        self.assertEqual(recipe["runs"], 10)
        self.assertTrue(recipe["editor"])
        self.assertIn("ship.idle.cpu_ms", recipe["decide"])
        self.assertIn("trace.cold.interval.editor_open_to_first_present.total_ms",
                      recipe["decide"])
        self.assertIn("trace.warm.interval.editor_open_to_first_present.total_ms",
                      recipe["decide"])
        # editor_first_frame / _settle are Pulp-UI-only diagnostics now.
        self.assertFalse(any("editor_first_frame" in d for d in recipe["decide"]))
        self.assertEqual(recipe["expect"], ["editor_attach_begin", "editor_first_present",
                                            "plugin_editor_frame", "gpu_present", "gpu_submit"])
        self.assertEqual(recipe["repaint_slice"], "view_repaint_request")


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

    def test_a_round_missing_a_count_is_not_a_determinism_failure(self):
        # N6: a truncated trace drops the round's slice metrics; that run is
        # inconclusive on its own and must not read as quality_changed.
        rounds_ = [{"trace.session.slice.clap_init.count": 2.0}, {},
                   {"trace.session.slice.clap_init.count": 2.0}]
        self.assertTrue(pm.quality_report(GROUPS, {"A": rounds_}, None)["ok"])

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

    def test_never_measured_deciding_metric_is_inconclusive(self):
        comparison = self.comparison(missing_decide=["trace.warm.interval.open.total_ms"])
        self.assertEqual(rpc.decide_verdict("compare", [self.run_()], comparison,
                                            {"ok": True}, []), "inconclusive")

    def test_fail_and_quality_outrank_everything(self):
        self.assertEqual(rpc.decide_verdict("compare", [self.run_("fail")], self.comparison(),
                                            {"ok": True}, []), "fail")
        self.assertEqual(rpc.decide_verdict("compare", [self.run_()], self.comparison(),
                                            {"ok": False}, []), "quality_changed")

    def test_aa_mode_flags_beyond_the_binomial_limit_are_noisy(self):
        comp = self.comparison()
        comp["flagged_raw"] = [f"m{i}" for i in range(20)]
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

    def test_unobserved_interval_makes_the_run_inconclusive(self):
        run = {"kind": "trace", "status": "ok", "reasons": [],
               "editor": {"status": "ok", "reason": ""},
               "trace": {"status": "ok", "integrity": {"truncated": False},
                         "expectations": {"status": "ok", "missing": [],
                                          "unverifiable": []},
                         "required_intervals": {"cold": ["open"], "warm": ["open"]},
                         "scenarios": {"cold": {"status": "ok", "intervals": {
                             "open": {"status": "ok"}}},
                                       "warm": {"status": "ok", "intervals": {
                             "open": {"status": "not_observed"}}}}},
               "scenarios": {}}
        rpc.classify_run(run, editor_requested=True)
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
        base = dict(runs=5, editor=False, idle_seconds=30, settle_seconds=2,
                    no_empty_baseline=False, frame_span="plugin_editor_frame",
                    floor_multiplier=1.0, min_runs=5, alpha=0.05, decide=[],
                    allow_presence_change=[], recipe=None,
                    repaint_slice="view_repaint_request")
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
        runs = self.runs({"A": [100.0, 102.0, 101.0, 99.0, 100.5],
                          "A'": [101.0, 100.0, 102.0, 100.5, 99.5]})
        doc = rpc.assemble("aa", self.args(), GROUPS, {"A": {}}, runs, ["A", "A'"],
                           running_pids=lambda: [])
        self.assertEqual(doc["verdict"], "within_noise")
        self.assertIn("quality", doc)
        self.assertEqual(doc["quality"]["visual_parity"], "not_checked")

    def test_effective_repaint_slice_is_recorded(self):
        args = self.args(runs=10, recipe="row10-editor-ab", repaint_slice="ui_repaint")
        runs = self.runs({"A": [100.0] * 10, "A'": [100.0] * 10})
        doc = rpc.assemble("aa", args, GROUPS, {"A": {}}, runs, ["A", "A'"],
                           running_pids=lambda: [])
        self.assertEqual(doc["config"]["repaint_slice"], "ui_repaint")
        self.assertEqual(doc["recipe"]["repaint_slice"], "ui_repaint")

    def test_truncated_trace_round_is_inconclusive_not_quality_changed(self):
        runs = self.runs({"A": [100.0, 102.0, 101.0, 99.0, 100.5],
                          "A'": [101.0, 100.0, 102.0, 100.5, 99.5]})
        for r in runs:
            r["kind"] = "trace"
            r["trace"] = {"status": "ok", "integrity": {"truncated": False}, "scenarios": {
                "session": {"status": "ok", "slices": {"clap_init": {
                    "status": "ok", "count": 2, "total_wall_ms": 0.3, "self_wall_ms": 0.3}}}},
                "counters": {}, "expectations": {"status": "ok"}}
        runs[1]["trace"]["integrity"]["truncated"] = True
        runs[1]["status"] = "inconclusive"
        doc = rpc.assemble("aa", self.args(), GROUPS, {"A": {}}, runs, ["A", "A'"],
                           running_pids=lambda: [])
        self.assertTrue(doc["quality"]["ok"])
        self.assertEqual(doc["verdict"], "inconclusive")

    def test_recipe_is_recorded_in_the_json(self):
        runs = self.runs({"baseline": [100.0, 102.0, 101.0, 99.0, 100.5],
                          "candidate": [101.0, 100.0, 102.0, 100.5, 99.5]})
        doc = rpc.assemble("compare", self.args(recipe="row10-editor-ab", alpha=0.01), GROUPS,
                           {"baseline": {}, "candidate": {}}, runs, ["baseline", "candidate"],
                           running_pids=lambda: [])
        self.assertEqual(doc["recipe"]["name"], "row10-editor-ab")
        self.assertFalse(doc["recipe"]["met"])  # 5 runs, the recipe needs 10

    def test_assemble_editor_requested_but_unmeasured_is_inconclusive(self):
        runs = self.runs({"baseline": [100.0, 102.0, 101.0, 99.0, 100.5],
                          "candidate": [101.0, 100.0, 102.0, 100.5, 99.5]})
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


class HoldRoundTwoTests(unittest.TestCase):
    """Regression tests for the 13258 round-2 HOLD."""
    IV = "editor_open_to_first_present"

    def test_startup_aa_without_editor_is_not_blocked_by_the_default_interval(self):
        # r2-f1: a traced startup launch without --editor gates the default
        # editor interval; it is not required, so the launch stays ok.
        rows = [slice_row("clap_init", 1_000_000, 1.0), slice_row("clap_activate", 3_000_000, 0.2),
                slice_row("clap_init", 50_000_000, 0.5), slice_row("clap_activate", 52_000_000, 0.2)]
        exp = pm.load_expectations("clap", [], None, True, GROUPS)
        t = pm.aggregate_trace(GROUPS, rows, [], {}, editor_measured=False,
                               editor_reason="not requested", expectations=exp)
        self.assertEqual(t["scenarios"]["cold"]["intervals"][self.IV]["status"], "inconclusive")
        run = {"kind": "trace", "status": "ok", "reasons": [],
               "editor": {"status": "not_requested", "reason": ""},
               "trace": {**t, "status": "ok",
                         "required_intervals": rpc.required_intervals(
                             argparse.Namespace(recipe=None, interval=[]))},
               "scenarios": {}}
        rpc.classify_run(run, editor_requested=False)
        self.assertEqual(run["status"], "ok", run["reasons"])
        # The recipe requires the interval in cold and warm.
        self.assertEqual(rpc.required_intervals(argparse.Namespace(
            recipe="row10-editor-ab", interval=["x:a->b"])),
            {"cold": [self.IV], "warm": [self.IV], "session": ["x"]})

    def test_wrapped_saved_trace_is_inconclusive(self):
        trace = {"status": "ok", "integrity": {"truncated": True},
                 "expectations": {"status": "ok"}, "scenarios": {}}
        self.assertEqual(rpc.trace_measurement_status(trace), "inconclusive")
        trace["integrity"]["truncated"] = False
        self.assertEqual(rpc.trace_measurement_status(trace), "ok")

    def test_pinned_interval_conflicts_are_refused(self):
        # r2-f2: a conflicting definition is refused; a missing one is added.
        recipe = pm.GATE_RECIPES["row10-editor-ab"]
        self.assertEqual(rpc.pin_recipe_intervals(GROUPS, recipe), [])
        groups = copy.deepcopy(pm.DEFAULT_SLICE_GROUPS)
        groups["render"]["intervals"] = [{"name": self.IV, "start": "editor_attach_begin",
                                          "end": "plugin_editor_frame"}]
        with self.assertRaises(pm.ConfigError):
            rpc.pin_recipe_intervals(pm.validate_groups(groups), recipe)
        groups["render"]["intervals"] = []
        self.assertEqual(rpc.pin_recipe_intervals(pm.validate_groups(groups), recipe),
                         [f"{self.IV}:editor_attach_begin->editor_first_present"])

    def test_interval_with_one_marker_for_both_ends_is_refused(self):
        with self.assertRaises(pm.ConfigError):
            pm.load_groups(None, (), ["same:editor_attach_begin->editor_attach_begin"])

    def test_repaint_override_drops_the_legacy_family_and_keeps_gpu_present(self):
        # r1-f4: both builds emit the selected marker; only the baseline emits
        # the legacy marker, and the frame-derived repaint count (taken from
        # the legacy marker) differs. Under the override neither is quality.
        key = "trace.session.slice.ui_repaint.count"
        old = "trace.session.slice.view_repaint_request.count"
        rf = "trace.frames.repaint_frames.count"
        gp = "trace.session.slice.gpu_present.count"
        base = [{key: 30.0, old: 10.0, rf: 10.0, gp: 60.0}] * 5
        cand = [{key: 30.0, rf: 0.0, gp: 60.0}] * 5
        comp = pm.compare(base, cand, allow_presence_change=["trace.*.slice.*"],
                          protected_slices=["ui_repaint"], repaint_slice="ui_repaint")
        self.assertIn("gpu_present", comp["protected_slices"])
        self.assertNotIn("view_repaint_request", comp["protected_slices"])
        report = pm.quality_report(GROUPS, {"baseline": base, "candidate": cand}, comp,
                                   repaint_slice="ui_repaint")
        self.assertTrue(report["ok"], report["reasons"])
        # The same rounds with the default marker: the legacy family is quality.
        comp = pm.compare(base, cand, allow_presence_change=["trace.*.slice.*"])
        self.assertFalse(pm.quality_report(GROUPS, {"baseline": base, "candidate": cand},
                                           comp)["ok"])
        # gpu_present stays protected under the override.
        cand = [{key: 30.0, rf: 10.0, old: 10.0, gp: 30.0 + i} for i in range(5)]
        comp = pm.compare(base, cand, allow_presence_change=["trace.*.slice.*"],
                          protected_slices=["ui_repaint"], repaint_slice="ui_repaint")
        report = pm.quality_report(GROUPS, {"baseline": base, "candidate": cand}, comp,
                                   repaint_slice="ui_repaint")
        self.assertFalse(report["ok"])
        self.assertIn(gp, report["quality_counts_moved"])
        cand = [{key: 30.0, rf: 10.0, old: 10.0, gp: 0.0}] * 5
        comp = pm.compare(base, cand, allow_presence_change=["trace.*.slice.*"],
                          protected_slices=["ui_repaint"], repaint_slice="ui_repaint")
        self.assertTrue(comp["metrics"][gp]["protected"])
        self.assertIn(gp, pm.quality_report(GROUPS, {"baseline": base, "candidate": cand}, comp,
                                            repaint_slice="ui_repaint")["quality_counts_moved"])

    def test_superseded_repaint_variation_is_diagnostic(self):
        # r1-f4: a replacement group leaves timer_driven at its default, so the
        # legacy repaint markers must be excluded by supersession, not by flag.
        sel = "trace.session.slice.ui_repaint.count"
        old = "trace.session.slice.view_repaint_request.count"
        gp = "trace.session.slice.gpu_present.count"
        groups = {"ui": {"editor": True, "timer_driven": False, "slices": ["ui_repaint"],
                         "counters": [], "timer_driven_slices": []}}
        rounds_ = [{sel: 30.0, old: 10.0 + i, gp: 60.0} for i in range(4)]
        report = pm.quality_report(groups, {"A": rounds_}, None, repaint_slice="ui_repaint")
        self.assertTrue(report["ok"], report["reasons"])
        self.assertIn(old, report["builds"]["A"]["diagnostic_varying"])
        # Control: the selected marker and gpu_present still gate determinism.
        rounds_ = [{sel: 30.0 + i, old: 10.0, gp: 60.0} for i in range(4)]
        self.assertFalse(pm.quality_report(groups, {"A": rounds_}, None,
                                           repaint_slice="ui_repaint")["ok"])

    def test_pinned_interval_endpoints_are_expectable_in_a_replacement_group(self):
        # r3-f1: the replacement file declares the interval but no slice owns
        # its endpoints; load_expectations must still accept them.
        groups = pm.load_groups(None, [], [])
        groups = {"only": {"editor": True, "timer_driven": False, "slices": ["x"], "counters": [],
                           "timer_driven_slices": [],
                           "intervals": [{"name": "open", "start": "attach_a", "end": "present_b"}]}}
        exp = pm.load_expectations("", ["attach_a", "present_b"], None, False, groups)
        self.assertEqual(exp["session"], ["attach_a", "present_b"])
        with self.assertRaises(pm.ConfigError):
            pm.load_expectations("", ["unrelated"], None, False, groups)

    def test_interval_only_endpoints_are_found_and_checked_in_the_slice_report(self):
        # r3-f1: the replacement group declares the interval and no slice entry
        # names its endpoints; the report must still carry them so a cold and a
        # warm pair satisfy the expectation, and a missing pair still fails.
        groups = {
            "lifecycle": {"editor": False, "timer_driven": False, "slices": ["clap_init"],
                          "counters": [], "timer_driven_slices": []},
            "only": {"editor": True, "timer_driven": False, "slices": [], "counters": [],
                     "timer_driven_slices": [],
                     "intervals": [{"name": "open", "start": "attach_a", "end": "present_b"}]}}
        rows = [slice_row("clap_init", 10, 1.0), slice_row("attach_a", 20, 0),
                slice_row("present_b", 30, 0), slice_row("clap_init", 100, 1.0),
                slice_row("attach_a", 110, 0), slice_row("present_b", 130, 0)]
        exp = pm.load_expectations("", ["attach_a", "present_b"], None, False, groups)
        t = pm.aggregate_trace(groups, rows, [], {}, editor_measured=True, expectations=exp)
        self.assertEqual(t["expectations"]["status"], "ok", t["expectations"])
        for scen in ("cold", "warm"):
            self.assertEqual(t["scenarios"][scen]["slices"]["attach_a"]["count"], 1)
        # Control: without the present marker the expectation is reported missing.
        t = pm.aggregate_trace(groups, [r for r in rows if r[0] != "present_b"], [], {},
                               editor_measured=True, expectations=exp)
        self.assertEqual(t["expectations"]["status"], "fail")
        self.assertIn("session:present_b", t["expectations"]["missing"])

    def test_recipe_diagnostics_are_out_of_the_determinism_gate(self):
        # r2-f3: editor_first_frame varies within a build; the recipe reports
        # it but its determinism gate ignores it.
        key = "trace.session.slice.editor_first_frame.count"
        other = "trace.session.slice.clap_init.count"
        rounds_ = [{key: 1.0 + (i % 2), other: 2.0} for i in range(4)]
        recipe = pm.GATE_RECIPES["row10-editor-ab"]
        report = pm.quality_report(GROUPS, {"A": rounds_}, None,
                                   diagnostic_slices=recipe["diagnostic_slices"])
        self.assertTrue(report["ok"], report["reasons"])
        self.assertEqual(report["builds"]["A"]["diagnostic_varying"], [key])
        self.assertFalse(pm.quality_report(GROUPS, {"A": rounds_}, None)["ok"])
        # A non-diagnostic event-driven count still has to be identical.
        rounds_ = [{key: 1.0, other: 2.0 + (i % 2)} for i in range(4)]
        self.assertFalse(pm.quality_report(GROUPS, {"A": rounds_}, None,
                                           diagnostic_slices=recipe["diagnostic_slices"])["ok"])

    def test_assemble_passes_the_recipe_diagnostics(self):
        import argparse as ap_
        runs = []
        for label in ("A", "A'"):
            for rnd in range(5):
                runs.append({"kind": "trace", "label": label, "round": rnd, "status": "ok",
                             "reasons": [], "host_load": {"before": [1, 1, 1],
                                                          "after": [1, 1, 1]},
                             "editor": {"status": "not_requested", "reason": ""},
                             "process": {"idle": {"status": "ok", "cpu_ms": 100.0 + rnd,
                                                  "window_s": 30}},
                             "trace": {"status": "ok", "integrity": {"truncated": False},
                                       "counters": {}, "expectations": {"status": "ok"},
                                       "scenarios": {"session": {"status": "ok", "slices": {
                                           "editor_first_frame": {
                                               "status": "ok", "count": 1 + rnd % 2,
                                               "total_wall_ms": 1.0, "self_wall_ms": 1.0}}}}},
                             "scenarios": {}})
        base = dict(runs=5, editor=False, idle_seconds=30, settle_seconds=2,
                    no_empty_baseline=False, frame_span="plugin_editor_frame",
                    floor_multiplier=1.0, min_runs=5, alpha=0.05, decide=[],
                    allow_presence_change=[], recipe=None, interval=[],
                    repaint_slice="view_repaint_request")
        doc = rpc.assemble("aa", ap_.Namespace(**base), GROUPS, {"A": {}}, runs, ["A", "A'"],
                           running_pids=lambda: [])
        self.assertFalse(doc["quality"]["ok"])
        doc = rpc.assemble("aa", ap_.Namespace(**{**base, "recipe": "row10-editor-ab"}), GROUPS,
                           {"A": {}}, runs, ["A", "A'"], running_pids=lambda: [])
        self.assertTrue(doc["quality"]["ok"], doc["quality"]["reasons"])
        self.assertEqual(doc["config"]["required_intervals"],
                         {"cold": [self.IV], "warm": [self.IV]})

    def test_flatten_round_carries_raf_and_combined_p95(self):
        # r2-f5: the flattened rAF and frame+rAF p95 values reach a round.
        trace = {"status": "ok", "trace": {
            "status": "ok", "integrity": {"truncated": False}, "scenarios": {}, "counters": {},
            "frames": {"status": "ok", "frames": 60, "frame_ms": {"p95": 4.0},
                       "raf_ms": {"p95": 1.5}, "frame_plus_raf_ms": {"p95": 5.25},
                       "layout_frames": 1, "repaint_frames": 2}}}
        flat = pm.flatten_round(None, trace)
        self.assertEqual(flat["trace.frames.raf_p95_ms"], 1.5)
        self.assertEqual(flat["trace.frames.frame_plus_raf_p95_ms"], 5.25)
        self.assertEqual(flat["trace.frames.p95_ms"], 4.0)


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

    def fake_processor(self, root: Path, rows: list[str]) -> Path:
        """A trace_processor stand-in: prints `rows` for the slice query, one
        empty frame row for the frame-cost query, and appends every query it
        was given to root/queries.sql."""
        processor = root / "processor"
        body = "\n".join(f"PULP_PERF_CAPTURE|slice|{r}" for r in rows)
        processor.write_text(f"""#!/bin/sh
if [ -f "$2" ]; then q=$(cat "$2"); else q="$2"; fi
printf '%s\n' "$q" >> "{root}/queries.sql"
if printf '%s' "$q" | grep -q PULP_FRAME_COST; then
  echo 'PULP_FRAME_COST|frame|-1|1|0|0|0|0|0|0|0|0|0|0|0'
else
  cat <<'ROWS'
{body}
ROWS
fi
""", encoding="utf-8")
        processor.chmod(0o755)
        return processor

    def analyze(self, rows, *extra):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            trace = root / "trace.pftrace"
            trace.write_bytes(b"trace")
            processor = self.fake_processor(root, rows)
            r = self.run_cli("--analyze-trace", str(trace), "--processor", str(processor),
                             *extra)
            log = root / "queries.sql"
            queries = log.read_text(encoding="utf-8") if log.exists() else ""
        doc = json.loads(r.stdout) if r.stdout.strip().startswith("{") else None
        return r, doc, queries

    # The lifecycle span fires twice (cold, then warm); timestamps in ns.
    SPLIT = ["clap_init|1000000|0|0", "clap_init|50000000|0|0"]

    def test_analyze_trace_custom_interval_duration_and_missing_end(self):
        # A custom pair through the CLI; nothing relies on the built-in interval.
        rows = self.SPLIT + ["a_begin|2000000|0|0", "a_done|4500000|0|0",
                             "a_begin|60000000|0|0", "a_done|61000000|0|0"]
        r, doc, _ = self.analyze(rows, "--interval", "my_open:a_begin->a_done")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        session = doc["trace"]["scenarios"]["session"]["intervals"]["my_open"]
        self.assertEqual((session["status"], session["count"], session["total_wall_ms"]),
                         ("ok", 2, 3.5))
        self.assertEqual(doc["trace"]["scenarios"]["cold"]["intervals"]["my_open"]
                         ["total_wall_ms"], 2.5)
        self.assertEqual(doc["config"]["required_intervals"], {"session": ["my_open"]})
        # The same trace with the second end dropped: a start with no end.
        r, _, _ = self.analyze(rows[:-1], "--interval", "my_open:a_begin->a_done")
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        # Requested but never observed: not measured.
        r, _, _ = self.analyze(self.SPLIT, "--interval", "my_open:a_begin->a_done")
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)

    def test_plain_saved_trace_without_editor_markers_is_ok(self):
        # The default group interval is reported, never required.
        r, doc, _ = self.analyze(self.SPLIT)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        iv = doc["trace"]["scenarios"]["cold"]["intervals"]["editor_open_to_first_present"]
        self.assertEqual(iv["status"], "not_observed")
        # A default-group start with no end is reported but does not block.
        r, _, _ = self.analyze(self.SPLIT + ["editor_attach_begin|2000000|0|0"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    RECIPE_MARKERS = ["plugin_editor_frame|3000000|1000000|1000000",
                      "gpu_present|3500000|100000|100000", "gpu_submit|3400000|100000|100000"]

    def test_recipe_unsplit_trace_is_inconclusive(self):
        # The lifecycle span fires once, so cold/warm are unsplit; every
        # session expectation is present, but the deciding intervals are not
        # measured per scenario.
        rows = ["clap_init|1000000|0|0", "editor_attach_begin|2000000|0|0",
                "editor_first_present|5000000|0|0"] + self.RECIPE_MARKERS
        r, doc, _ = self.analyze(rows, "--recipe", "row10-editor-ab")
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)
        self.assertEqual(doc["trace"]["expectations"]["status"], "ok")
        self.assertEqual(doc["trace"]["scenarios"]["cold"]["status"], "unsplit")
        # Split, with both scenario intervals measured: ok.
        editor = ["editor_attach_begin|2000000|0|0", "editor_first_present|5000000|0|0",
                  "editor_attach_begin|60000000|0|0", "editor_first_present|61000000|0|0"]
        r, _, _ = self.analyze(self.SPLIT + editor + self.RECIPE_MARKERS,
                               "--recipe", "row10-editor-ab")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        # Split, but the warm editor never presented: not measured.
        r, _, _ = self.analyze(self.SPLIT + editor[:3] + self.RECIPE_MARKERS,
                               "--recipe", "row10-editor-ab")
        self.assertEqual(r.returncode, 3, r.stdout + r.stderr)

    def test_recipe_refuses_a_group_file_that_redefines_its_interval(self):
        # The recipe pins the interval's endpoints.
        groups = copy.deepcopy(pm.DEFAULT_SLICE_GROUPS)
        groups["render"]["intervals"] = [{"name": "editor_open_to_first_present",
                                          "start": "editor_attach_begin",
                                          "end": "gpu_present"}]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "groups.json"
            path.write_text(json.dumps(groups), encoding="utf-8")
            r, _, _ = self.analyze(self.SPLIT, "--recipe", "row10-editor-ab",
                                   "--slice-groups", str(path))
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertIn("pins interval", r.stderr)
            # The same redefinition without the recipe is allowed.
            r, _, _ = self.analyze(self.SPLIT, "--slice-groups", str(path))
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            # A group file that lacks the interval gets the pinned definition.
            groups["render"]["intervals"] = []
            path.write_text(json.dumps(groups), encoding="utf-8")
            _, doc, _ = self.analyze(self.SPLIT, "--recipe", "row10-editor-ab",
                                     "--slice-groups", str(path))
        iv = doc["trace"]["scenarios"]["session"]["intervals"]["editor_open_to_first_present"]
        self.assertEqual((iv["start"], iv["end"]), ("editor_attach_begin", "editor_first_present"))

    def test_recipe_repaint_override_reaches_the_query_and_the_receipt(self):
        # Through the CLI, an unregistered marker is queried and recorded.
        _, doc, queries = self.analyze(self.SPLIT, "--recipe", "row10-editor-ab",
                                       "--repaint-slice", "ui_repaint_marker")
        self.assertIn("'ui_repaint_marker'", queries)
        self.assertEqual(doc["config"]["repaint_slice"], "ui_repaint_marker")
        self.assertEqual(doc["config"]["recipe"], "row10-editor-ab")
        self.assertIn("ui_repaint_marker", doc["trace"]["scenarios"]["session"]["slices"])
        # The recipe default applies when no override is given.
        _, doc, queries = self.analyze(self.SPLIT, "--recipe", "row10-editor-ab")
        self.assertEqual(doc["config"]["repaint_slice"], "view_repaint_request")
        self.assertNotIn("ui_repaint_marker", queries)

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
