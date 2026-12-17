#!/usr/bin/env python3
"""Tests for tools/ci/flake_exoneration.py (the merge-group flake-exoneration verdict).

All GitHub reads are stubbed. What must hold:
- a failure seen on no other pull request (a real failure) is never excused:
  the negative control;
- a failure seen on 2 or more OTHER pull requests' head runs, passing on main's
  tip, is excused; 1 other pull request is not enough;
- corroboration counts pull requests, not runs or heads; it never counts a pull
  request in this group, a merge-group run, or a run whose base is not main;
- a test the change touches (named in a changed file, or a declared input or
  command path changed) is never excused, and an unread change scope touches
  everything;
- a test that did not pass in main's tip report (new, or red there) is never
  excused, and unread main evidence excuses nothing;
- a build failure is never excused: a "not run" test that ctest did not skip on
  purpose, or a failing test whose output carries a compiler/CMake error;
- the run must be clean otherwise: ctest exit 8, and every test ctest listed as
  failed is in the JUnit report;
- `gate` in enforce mode runs the tests --stop-on-failure skipped and judges the
  union; it returns 0 and writes a record only when that union is excused;
- shadow is the default and the kill switch: any mode other than `enforce`
  (unset included) fails as before and writes no record.

Run:
    python3 tools/ci/test_flake_exoneration.py
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import flake_exoneration as fx  # noqa: E402

NOW = dt.datetime(2026, 11, 9, 12, 0, tzinfo=dt.timezone.utc)
FLAKY = "Mixer meter settles under load"
REAL = "Mixer gain law is unity at 0 dB"


def case(name: str, status: str = "run", labels: str = "", out: str = "", skip: str = "") -> str:
    props = f'<property name="cmake_labels" value="{labels}"/>' if labels else ""
    body = ""
    if status == "fail":
        body = '<failure message="Failed"/>'
    elif status == "notrun":
        body = f'<skipped message="{skip}"/>'
    return (f'<testcase name="{name}" status="{status}">{body}<properties>{props}</properties>'
            f"<system-out>{out}</system-out></testcase>")


def junit(*cases: str) -> str:
    return '<?xml version="1.0"?><testsuite>' + "".join(cases) + "</testsuite>"


def write(path: Path, text: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return path


def report(*cases: str) -> fx.RunReport:
    with tempfile.TemporaryDirectory() as d:
        return fx.read_junit([write(Path(d) / "j.xml", junit(*cases))])


MAIN_GREEN = fx.MainPasses("900", frozenset({FLAKY, REAL, "other"}))
SCOPE = fx.Scope(frozenset({11000}), frozenset({"core/audio/src/mixer.cpp"}))


def evidence(rep: fx.RunReport, by_pr: dict | None = None, *, main=MAIN_GREEN, scope=SCOPE,
             touched=None, det=None, exit_code=8, last_failed=None) -> fx.Evidence:
    return fx.Evidence(rep, exit_code, tuple(rep.failing) if last_failed is None else last_failed,
                       by_pr or {}, main, scope, touched or {}, det or set())


class VerdictTests(unittest.TestCase):
    def test_negative_control_a_real_failure_is_never_excused(self) -> None:
        rep = report(case(REAL, "fail"), case("other"))
        r = fx.verdict(evidence(rep, {}))
        self.assertFalse(r["excused"])
        self.assertIn("0 other pull request", r["tests"][REAL]["reason"])

    def test_flake_seen_on_two_other_prs_is_excused(self) -> None:
        rep = report(case(FLAKY, "fail"))
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}))
        self.assertTrue(r["excused"], r)
        self.assertEqual(r["tests"][FLAKY]["reason"], "OCCURS_ON_OTHER_CLS")
        self.assertEqual(r["tests"][FLAKY]["other_prs"], [11001, 11002])

    def test_one_other_pr_is_not_enough(self) -> None:
        rep = report(case(FLAKY, "fail"))
        r = fx.verdict(evidence(rep, {FLAKY: {11001}}))
        self.assertFalse(r["excused"])
        self.assertIn("1 other pull request", r["tests"][FLAKY]["reason"])

    def test_one_real_failure_beside_a_flake_fails_the_run(self) -> None:
        rep = report(case(FLAKY, "fail"), case(REAL, "fail"))
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}))
        self.assertTrue(r["tests"][FLAKY]["excused"])
        self.assertFalse(r["excused"])

    def test_a_touched_test_is_never_excused(self) -> None:
        rep = report(case(FLAKY, "fail"))
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002, 11003}},
                                touched={FLAKY: "named in changed file test/test_mixer.cpp"}))
        self.assertFalse(r["excused"])
        self.assertIn("touched by this change", r["tests"][FLAKY]["reason"])

    def test_a_test_new_to_this_change_is_never_excused(self) -> None:
        rep = report(case("brand new test", "fail"))
        r = fx.verdict(evidence(rep, {"brand new test": {11001, 11002}}))
        self.assertFalse(r["excused"])
        self.assertIn("did not pass on main", r["tests"]["brand new test"]["reason"])

    def test_unread_main_excuses_nothing(self) -> None:
        rep = report(case(FLAKY, "fail"))
        main = fx.MainPasses("900", frozenset(), "main's JUnit report could not be read")
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}, main=main))
        self.assertFalse(r["excused"])

    def test_unread_scope_excuses_nothing(self) -> None:
        rep = report(case(FLAKY, "fail"))
        scope = fx.Scope(frozenset(), frozenset(), "compare truncated its commit list")
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}, scope=scope))
        self.assertFalse(r["excused"])

    def test_deterministic_test_is_never_excused(self) -> None:
        rep = report(case(FLAKY, "fail", labels="pr-fast"))
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}, det={FLAKY}))
        self.assertFalse(r["excused"])

    def test_missing_executable_is_a_build_failure(self) -> None:
        rep = report(case(FLAKY, "fail"), case("pulp-test-mixer", "notrun", skip="Unable to find executable"))
        self.assertIn("pulp-test-mixer", rep.build_failures)
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}))
        self.assertFalse(r["excused"])
        self.assertTrue(any("build failure" in x for x in r["run_reasons"]))

    def test_deliberate_skips_are_not_build_failures(self) -> None:
        rep = report(case(FLAKY, "fail"), case("a", "notrun", skip="SKIP_RETURN_CODE=77"),
                     case("b", "notrun", skip="SKIP_REGULAR_EXPRESSION_MATCHED"))
        self.assertEqual(rep.build_failures, {})
        self.assertTrue(fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}))["excused"])

    def test_compile_error_output_is_a_build_failure(self) -> None:
        rep = report(case(FLAKY, "fail", out="main.cpp:3:1: error: expected ';'"))
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}))
        self.assertFalse(r["excused"])
        self.assertIn("build failure", r["tests"][FLAKY]["reason"])

    def test_ctest_exit_other_than_tests_failed_is_never_excused(self) -> None:
        rep = report(case(FLAKY, "fail"))
        self.assertFalse(fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}, exit_code=1))["excused"])

    def test_a_failure_ctest_saw_but_junit_did_not_is_never_excused(self) -> None:
        rep = report(case(FLAKY, "fail"))
        r = fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}, last_failed=(FLAKY, "crashed before junit")))
        self.assertFalse(r["excused"])

    def test_no_failing_test_is_never_excused(self) -> None:
        self.assertFalse(fx.verdict(evidence(report(case("ok")), {}))["excused"])


class ScopeAndTouchTests(unittest.TestCase):
    def test_compare_payload_yields_prs_and_files(self) -> None:
        s = fx.scope_from_compare({"total_commits": 2, "commits": [
            {"commit": {"message": "Merge pull request #11001 from x/y\n\nbody"},
             "parents": [{"sha": "base"}, {"sha": "prhead"}]},
            {"commit": {"message": "fix: mixer"}}],
            "files": [{"filename": "a.cpp"}, {"filename": "b.cpp", "previous_filename": "old.cpp"}]})
        self.assertTrue(s.read)
        self.assertEqual(s.prs, {11001})
        self.assertEqual(s.files, {"a.cpp", "b.cpp", "old.cpp"})

    def test_compare_records_each_group_prs_head(self) -> None:
        s = fx.scope_from_compare({"total_commits": 1, "files": [], "commits": [
            {"commit": {"message": "Merge pull request #11001 from x/y"},
             "parents": [{"sha": "base"}, {"sha": "prhead"}]}]})
        self.assertEqual(s.pr_heads, {"prhead"})

    def test_a_group_pr_without_a_recorded_head_leaves_the_scope_unread(self) -> None:
        s = fx.scope_from_compare({"total_commits": 1, "files": [], "commits": [
            {"commit": {"message": "Merge pull request #11001 from x/y"}, "parents": [{"sha": "base"}]}]})
        self.assertFalse(s.read)
        self.assertIn("11001", s.reason)

    def test_truncated_compare_is_unread(self) -> None:
        self.assertFalse(fx.scope_from_compare({"total_commits": 300, "commits": [{}] * 250, "files": []}).read)
        self.assertFalse(fx.scope_from_compare({"total_commits": 1, "commits": [{}],
                                                "files": [{"filename": f"{i}"} for i in range(300)]}).read)
        self.assertFalse(fx.scope_from_compare(None).read)

    def test_name_in_changed_file_and_changed_input_touch_a_test(self) -> None:
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            write(root / "test/test_mixer.cpp", f'TEST_CASE("{FLAKY}", "[mixer]") {{}}')
            write(root / "tools/ci/check.py", "pass")
            scope = fx.Scope(frozenset(), frozenset({"test/test_mixer.cpp", "tools/ci/check.py"}))
            t = fx.touched_tests([FLAKY, "check-selftest", "untouched"], scope, root,
                                 {"check-selftest": ["tools/ci"]}, {})
            self.assertIn("test/test_mixer.cpp", t[FLAKY])
            self.assertIn("tools/ci", t["check-selftest"])
            self.assertNotIn("untouched", t)

    def test_unread_scope_touches_everything(self) -> None:
        t = fx.touched_tests([FLAKY], fx.Scope(frozenset(), frozenset(), "compare unreadable"), Path("."), {}, {})
        self.assertIn(FLAKY, t)


class BaseEvidenceTests(unittest.TestCase):
    """main evidence is read from the merge group's own base, not main's current tip."""

    def obs(self, sha: str, evidence: bool = True, run_id: str = "900", contexts=()):
        return fx.bpd.SuiteObservation(run_id=run_id, lane="main",
                                       conclusion="success" if evidence else "",
                                       execution=fx.bpd.EXECUTED if evidence else fx.bpd.NOT_EXECUTED,
                                       head_sha=sha, contexts=contexts)

    def test_a_red_context_elsewhere_does_not_stop_the_walk(self) -> None:
        # The base is "evidence" because a drift check failed, but its suite was
        # skipped: the walk must go on to a commit whose suite ran.
        ctx = (fx.bpd.ContextResult("drift", "failure", run_id="55"),
               fx.bpd.ContextResult(fx.bpd.SUITE_CONTEXT, "skipped", execution=fx.bpd.NOT_EXECUTED,
                                    run_id="56"))
        red = self.obs("base1", run_id="55", contexts=ctx)
        self.assertTrue(red.is_evidence, "control: the base reads as evidence")
        self.assertFalse(fx.suite_executed(red))
        walked = []
        fx.observe_base("o/r", "base1", head_obs_fn=lambda r, sha: red,
                        walk_fn=lambda r, sha: walked.append(sha))
        self.assertEqual(walked, ["base1"])

    def test_a_pending_context_elsewhere_does_not_skip_a_base_whose_suite_ran(self) -> None:
        ctx = (fx.bpd.ContextResult("drift", "", run_id=""),
               fx.bpd.ContextResult(fx.bpd.SUITE_CONTEXT, "success", execution=fx.bpd.EXECUTED,
                                    run_id="56"))
        pending = self.obs("base1", run_id="56", contexts=ctx)
        self.assertFalse(pending.is_evidence, "control: the observation as a whole is not evidence yet")
        self.assertTrue(fx.suite_executed(pending))
        walked = []
        got = fx.observe_base("o/r", "base1", head_obs_fn=lambda r, sha: pending,
                              walk_fn=lambda r, sha: walked.append(sha))
        self.assertEqual((walked, got[1:]), ([], ("base1", 0)), "the base itself is read, not an ancestor")

    def test_the_suite_run_is_read_not_the_first_red_context(self) -> None:
        ctx = (fx.bpd.ContextResult("drift", "failure", run_id="55"),
               fx.bpd.ContextResult(fx.bpd.SUITE_CONTEXT, "success", execution=fx.bpd.EXECUTED,
                                    run_id="56"))
        seen: list = []
        m = fx.main_passes("o/r", junit_fn=self.junit_fn(seen), base_sha="base1",
                           base_fn=lambda r, sha: (self.obs(sha, run_id="55", contexts=ctx), sha, 0))
        self.assertEqual((seen, m.run_id), (["56"], "56"))

    def junit_fn(self, seen: list):
        return lambda repo, rid: seen.append(rid) or junit(case(FLAKY), case("other")).encode()

    SUITE = (fx.bpd.ContextResult(fx.bpd.SUITE_CONTEXT, "success", execution=fx.bpd.EXECUTED, run_id="777"),)

    def test_a_base_without_a_suite_context_is_unread(self) -> None:
        # An aggregate "executed" with no macOS suite context says nothing about
        # the suite; its run_id could be another workflow's.
        bare = self.obs("base1", run_id="55")
        self.assertFalse(fx.suite_executed(bare))
        self.assertTrue(fx.suite_executed(self.obs("base1", run_id="55", contexts=self.SUITE)),
                        "control: the same observation with its suite context counts")
        seen: list = []
        m = fx.main_passes("o/r", junit_fn=self.junit_fn(seen), base_sha="base1",
                           base_fn=lambda r, sha: (bare, sha, 0))
        self.assertFalse(m.read)
        self.assertIn("suite context", m.reason)
        self.assertEqual(seen, [], "no JUnit is read from an unrelated run")
        walked = []
        fx.observe_base("o/r", "base1", head_obs_fn=lambda r, sha: bare,
                        walk_fn=lambda r, sha: walked.append(sha))
        self.assertEqual(walked, ["base1"], "the walk goes on past it")

    def test_the_base_gate_is_read_not_mains_tip(self) -> None:
        seen: list = []
        tip_read = []
        m = fx.main_passes("o/r", observe_fn=lambda r: tip_read.append(r),
                           junit_fn=self.junit_fn(seen), base_sha="base1",
                           base_fn=lambda r, sha: (self.obs(sha, run_id="777", contexts=self.SUITE), sha, 0))
        self.assertTrue(m.read, m.reason)
        self.assertEqual((m.run_id, m.sha, m.distance), ("777", "base1", 0))
        self.assertIn(FLAKY, m.passed)
        self.assertEqual(tip_read, [], "the tip must not be consulted when a base is given")
        self.assertEqual(seen, ["777"])

    def test_a_base_that_ran_nothing_walks_first_parent(self) -> None:
        heads = {"base1": self.obs("base1", evidence=False, run_id="1"), "p2": self.obs("p2", run_id="2")}
        walked = []

        def walk(repo, sha):
            walked.append(sha)
            return ("p2", 2, heads["p2"])
        found = fx.observe_base("o/r", "base1", head_obs_fn=lambda r, sha: heads.get(sha), walk_fn=walk)
        self.assertEqual(walked, ["base1"])
        self.assertEqual((found[1], found[2], found[0].run_id), ("p2", 2, "2"))

    def test_the_walk_starts_at_the_base(self) -> None:
        # The default walk is the shadow's first-parent walk rooted at the base.
        calls = []
        real = fx.fes._walk_first_parent
        fx.fes._walk_first_parent = lambda *a, **k: calls.append(a) or None
        try:
            self.assertIsNone(fx.observe_base("o/r", "base1", head_obs_fn=lambda r, sha: None))
        finally:
            fx.fes._walk_first_parent = real
        repo, lookback, hours, tip_fn, _step, _head = calls[0]
        self.assertEqual((repo, lookback, hours, tip_fn("o/r")), ("o/r", fx.fes.MAIN_LOOKBACK,
                                                                   fx.WINDOW_HOURS, "base1"))

    def test_the_walk_accepts_an_ancestor_by_its_suite_alone(self) -> None:
        now = dt.datetime(2026, 12, 13, 12, 0, tzinfo=dt.timezone.utc)
        parents = {"base1": ("p1", now), "p1": ("p2", now), "p2": ("p3", now)}
        ran = (fx.bpd.ContextResult("drift", "", run_id=""),
               fx.bpd.ContextResult(fx.bpd.SUITE_CONTEXT, "success", execution=fx.bpd.EXECUTED,
                                    run_id="56"))
        skipped = (fx.bpd.ContextResult(fx.bpd.SUITE_CONTEXT, "success", execution=fx.bpd.NOT_EXECUTED,
                                        run_id="55"),)
        heads = {"base1": self.obs("base1", run_id="55", contexts=skipped),
                 "p1": self.obs("p1", run_id="56", contexts=ran),
                 "p2": self.obs("p2", run_id="57", contexts=self.SUITE)}
        self.assertFalse(heads["p1"].is_evidence, "control: p1 has a context still pending")
        real = fx.fes.first_parent_step
        fx.fes.first_parent_step = lambda repo, sha: parents.get(sha)
        try:
            found = fx.observe_base("o/r", "base1", head_obs_fn=lambda r, sha: heads.get(sha))
        finally:
            fx.fes.first_parent_step = real
        self.assertEqual((found[1], found[2]), ("p1", 1), "the newest ancestor whose suite ran, not p2")

    def test_negative_control_no_executed_gate_near_the_base_is_unread(self) -> None:
        m = fx.main_passes("o/r", junit_fn=self.junit_fn([]), base_sha="base1",
                           base_fn=lambda r, sha: None)
        self.assertFalse(m.read)
        self.assertIn("base1", m.reason)
        rep = report(case(FLAKY, "fail"))
        self.assertFalse(fx.verdict(evidence(rep, {FLAKY: {11001, 11002}}, main=m))["excused"])

    def test_without_a_base_mains_tip_is_read_as_before(self) -> None:
        m = fx.main_passes("o/r", observe_fn=lambda r: self.obs("tip", evidence=False),
                           junit_fn=self.junit_fn([]))
        self.assertFalse(m.read)
        self.assertIn("did not execute", m.reason)

    def test_base_sha_defaults_from_the_step_environment(self) -> None:
        old = os.environ.get("TRUSTED_BASE_SHA")
        os.environ["TRUSTED_BASE_SHA"] = "envbase"
        try:
            a = fx.build_parser().parse_args(["gate", "--repo", "o/r", "--merge-sha", "m", "--ctest-exit", "8",
                                              "--build-dir", "b", "--source-root", "s", "--junit", "j",
                                              "--selected-json", "x", "--label-exclude", "l",
                                              "--record-out", "r"])
        finally:
            if old is None:
                os.environ.pop("TRUSTED_BASE_SHA", None)
            else:
                os.environ["TRUSTED_BASE_SHA"] = old
        self.assertEqual(a.base_sha, "envbase")


class CorroborationTests(unittest.TestCase):
    def run_(self, rid: int, pr: int | None, base: str = "main", conclusion: str = "failure",
             hours_ago: float = 1) -> dict:
        prs = [] if pr is None else [{"number": pr, "base": {"ref": base}}]
        return {"id": rid, "conclusion": conclusion, "pull_requests": prs,
                "created_at": (NOW - dt.timedelta(hours=hours_ago)).isoformat().replace("+00:00", "Z")}

    def test_counts_distinct_other_prs_only(self) -> None:
        runs = [self.run_(1, 11001), self.run_(2, 11001), self.run_(3, 11002), self.run_(4, 11000),
                self.run_(5, 11003, base="release"), self.run_(6, None), self.run_(7, 11004, conclusion="success")]
        table = fx.failures_by_pr("o/r", runs, {11000}, [FLAKY], failing_fn=lambda repo, rid: [FLAKY, "x"],
                                  lookup=lambda sha: None, min_other_prs=99)
        self.assertEqual(table[FLAKY], {11001, 11002})
        self.assertNotIn("x", table)

    def test_a_dependent_corroborating_pr_does_not_count(self) -> None:
        runs = [self.run_(1, 11001), self.run_(2, 11002), self.run_(3, 11003)]
        table = fx.failures_by_pr("o/r", runs, set(), [FLAKY], failing_fn=lambda repo, rid: [FLAKY],
                                  lookup=lambda sha: None, independent=lambda r, pr, t: pr != 11002,
                                  min_other_prs=99)
        self.assertEqual(table[FLAKY], {11001, 11003})

    def test_reading_stops_once_corroborated(self) -> None:
        reads = []
        runs = [self.run_(i, 11000 + i) for i in range(1, 6)]
        fx.failures_by_pr("o/r", runs, set(), [FLAKY], lookup=lambda sha: None,
                          failing_fn=lambda repo, rid: reads.append(rid) or [FLAKY])
        self.assertEqual(reads, ["1", "2"])

    def test_only_a_full_suite_run_corroborates(self) -> None:
        ran = [{"name": "macos", "steps": [{"name": fx.FULL_SUITE_STEP, "conclusion": "failure"}]}]
        skipped = [{"name": "macos", "steps": [{"name": fx.FULL_SUITE_STEP, "conclusion": "skipped"}]},
                   {"name": "Linux (x64)", "steps": [{"name": fx.FULL_SUITE_STEP, "conclusion": "failure"}]}]
        self.assertTrue(fx.full_suite_ran(ran))
        self.assertFalse(fx.full_suite_ran(skipped))
        blob = junit(case("a", "fail"), case("b")).encode()
        self.assertEqual(fx.failing_names_from_junit_bytes(blob), ("a",))

    def test_a_run_without_its_pr_list_is_resolved_from_its_head_commit(self) -> None:
        run = dict(self.run_(1, None), head_sha="h1")
        pulls = {"h1": [{"number": 11005, "base": {"ref": "main"}}]}
        self.assertEqual(fx.run_pr(run, pulls.get), 11005)
        stacked = {"h1": [{"number": 1, "base": {"ref": "main"}}, {"number": 2, "base": {"ref": "main"}}]}
        self.assertIsNone(fx.run_pr(run, stacked.get))
        self.assertIsNone(fx.run_pr(run, {"h1": [{"number": 3, "base": {"ref": "feature/x"}}]}.get))

    def test_window_stops_at_older_runs(self) -> None:
        pages = {1: [self.run_(1, 1, hours_ago=2), self.run_(2, 2, hours_ago=30)], 2: [self.run_(3, 3)]}
        runs = fx.recent_pr_runs("o/r", 24, now=NOW, page_fn=lambda p: pages.get(p, []))
        self.assertEqual([r["id"] for r in runs], [1])


class GateTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.build = self.root / "build"
        self.junit = write(self.build / "ctest.junit.xml", junit(case("other"), case(FLAKY, "fail")))
        write(self.build / "Testing/Temporary/LastTestsFailed.log", f"2:{FLAKY}\n")
        self.selected = write(self.root / "selected.json", json.dumps(
            {"tests": [{"name": n, "command": []} for n in ("other", FLAKY, "later-1", "later-2")]}))
        self.summaries: list[str] = []

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def args(self, mode: str | None = "enforce", ctest_exit: int = 8) -> argparse.Namespace:
        return fx.build_parser().parse_args([
            "gate", "--repo", "o/r", "--merge-sha", "abc", "--ctest-exit", str(ctest_exit),
            "--build-dir", str(self.build), "--source-root", str(self.root), "--junit", str(self.junit),
            "--selected-json", str(self.selected), "--label-exclude", "slow",
            "--work-dir", str(self.root / "work"), "--record-out", str(self.root / "rec/flake-excusal.json"),
            "--run-id", "42"] + ([] if mode is None else ["--mode", mode]))

    def collect(self, by_pr):
        return lambda a, rep, sel: {"scope": SCOPE, "by_pr": by_pr,
                                    "main": fx.MainPasses("900", frozenset({FLAKY, "other", "later-1", "later-2"}),
                                                          sha="base0", distance=1),
                                    "script_inputs": {}, "commands": {}}

    def remainder_run(self, cases: list[str], rc: int = 0, failed: str = ""):
        calls = []

        def run(names, a, workdir):
            calls.append(list(names))
            write(workdir / "remainder.junit.xml", junit(*cases))
            if failed:
                write(self.build / "Testing/Temporary/LastTestsFailed.log", failed)
            return rc
        return run, calls

    def gate(self, a, by_pr, run_remainder=None) -> int:
        return fx.cmd_gate(a, collect=self.collect(by_pr), run_remainder=run_remainder,
                           write_summary=self.summaries.append)

    def test_enforce_runs_the_skipped_tests_then_excuses(self) -> None:
        run, calls = self.remainder_run([case("later-1"), case("later-2")])
        rc = self.gate(self.args(), {FLAKY: {11001, 11002}}, run)
        self.assertEqual(rc, 0)
        self.assertEqual(calls, [["later-1", "later-2"]])
        rec = json.loads((self.root / "rec/flake-excusal.json").read_text(encoding="utf-8"))
        self.assertEqual(rec["schema"], fx.SCHEMA)
        self.assertEqual(rec["run_id"], "42")
        self.assertEqual((rec["main_run_id"], rec["main_sha"], rec["main_distance"]), ("900", "base0", 1),
                         "the record names the commit whose gate supplied the passing evidence")
        self.assertEqual([t["name"] for t in rec["tests"]], [FLAKY])
        merged = fx.read_junit([self.junit])
        self.assertEqual(merged.ran, {"other", FLAKY, "later-1", "later-2"})
        self.assertIn("Excused", self.summaries[-1])

    def test_a_real_failure_in_the_skipped_tests_fails_the_run(self) -> None:
        run, _ = self.remainder_run([case("later-1", "fail"), case("later-2")], rc=8, failed="3:later-1\n")
        rc = self.gate(self.args(), {FLAKY: {11001, 11002}}, run)
        self.assertEqual(rc, 8)
        self.assertFalse((self.root / "rec/flake-excusal.json").exists())
        failed = (self.build / "Testing/Temporary/LastTestsFailed.log").read_text(encoding="utf-8")
        self.assertIn(FLAKY, failed)
        self.assertIn("later-1", failed)

    def test_skipped_tests_that_still_did_not_run_fail_the_run(self) -> None:
        run, _ = self.remainder_run([case("later-1")])
        self.assertEqual(self.gate(self.args(), {FLAKY: {11001, 11002}}, run), 8)

    def test_remainder_ctest_error_fails_the_run(self) -> None:
        run, _ = self.remainder_run([case("later-1"), case("later-2")], rc=1)
        self.assertEqual(self.gate(self.args(), {FLAKY: {11001, 11002}}, run), 8)

    def test_not_excused_fails_as_before_without_running_more(self) -> None:
        run, calls = self.remainder_run([])
        self.assertEqual(self.gate(self.args(), {FLAKY: {11001}}, run), 8)
        self.assertEqual(calls, [])
        self.assertFalse((self.root / "rec/flake-excusal.json").exists())

    def test_kill_switch_shadow_fails_as_before(self) -> None:
        run, calls = self.remainder_run([case("later-1"), case("later-2")])
        for mode in ("shadow", "off", "SHADOW", ""):
            self.assertEqual(self.gate(self.args(mode=mode), {FLAKY: {11001, 11002}}, run), 8)
        self.assertEqual(calls, [])
        self.assertFalse((self.root / "rec/flake-excusal.json").exists())
        self.assertIn("shadow", self.summaries[-1])

    def test_mode_resolution(self) -> None:
        self.assertEqual(fx.resolve_mode(None), fx.MODE_SHADOW)
        self.assertEqual(fx.resolve_mode(""), fx.MODE_SHADOW)
        self.assertEqual(fx.resolve_mode("Enforce"), fx.MODE_ENFORCE)
        self.assertEqual(fx.resolve_mode("shadow"), fx.MODE_SHADOW)
        self.assertEqual(fx.resolve_mode("anything-else"), fx.MODE_SHADOW)

    def test_passing_run_is_untouched(self) -> None:
        self.assertEqual(self.gate(self.args(ctest_exit=0), {}), 0)
        self.assertEqual(self.summaries, [])

    def test_missing_last_tests_failed_is_unread(self) -> None:
        (self.build / "Testing/Temporary/LastTestsFailed.log").unlink()
        self.assertIsNone(fx.read_last_failed(self.build))
        run, _ = self.remainder_run([case("later-1"), case("later-2")])
        self.assertEqual(self.gate(self.args(), {FLAKY: {11001, 11002}}, run), 8)

    def test_remainder_keeps_the_excused_output_log(self) -> None:
        log = write(self.build / "Testing/Temporary/LastTest.log", "first run output")
        a = self.args()
        work = self.root / "work"
        work.mkdir(parents=True, exist_ok=True)
        real = fx._run_ctest_remainder
        fx._run_ctest_remainder = lambda names, a, w: (log.write_text("remainder", encoding="utf-8"), 0)[1]
        try:
            self.assertEqual(fx.run_ctest_remainder(["later-1"], a, work), 0)
        finally:
            fx._run_ctest_remainder = real
        self.assertEqual(log.read_text(encoding="utf-8"), "first run output")
        self.assertEqual(log.with_name("LastTest.remainder.log").read_text(encoding="utf-8"), "remainder")

    def test_cli_error_fails_as_before(self) -> None:
        argv = ["flake_exoneration.py"] + [x for x in [
            "gate", "--repo", "o/r", "--merge-sha", "abc", "--ctest-exit", "8",
            "--build-dir", str(self.build), "--source-root", str(self.root),
            "--junit", str(self.root / "missing.xml"), "--selected-json", str(self.selected),
            "--label-exclude", "slow", "--record-out", str(self.root / "r.json")]]
        self.assertEqual(fx.main(argv), 8)


class TrustedGateWorkflowTests(unittest.TestCase):
    """build.yml runs the merge-group gate from the queue base, not the group.

    The snippet is cut from the workflow and run in a scratch repository whose
    base commit and working tree carry different stub gates, so the test shows
    which copy judged the run rather than grepping for it.
    """

    START = 'if [ "$ctest_exit" -ne 0 ] && [ "$GITHUB_EVENT_NAME" = merge_group ]'
    END = '            ctest_exit="$gate_exit"\n          fi\n'

    @classmethod
    def setUpClass(cls) -> None:
        workflow = (HERE.parents[1] / ".github/workflows/build.yml").read_text(encoding="utf-8")
        start = workflow.index(cls.START)
        cls.snippet = workflow[start:workflow.index(cls.END, start) + len(cls.END)]
        step = workflow[workflow.rindex("- name:", 0, start):start]
        cls.step_env = step

    def test_base_sha_is_the_queue_base(self) -> None:
        self.assertIn("TRUSTED_BASE_SHA: ${{ github.event.merge_group.base_sha }}", self.step_env)
        self.assertNotIn("python3 tools/ci/flake_exoneration.py gate", self.snippet)

    def _run(self, base_has_gate: bool = True, base_sha: str | None = None) -> tuple[str, str]:
        import shutil
        import subprocess
        bash, git = shutil.which("bash"), shutil.which("git")
        if not bash or not git or sys.platform == "win32":
            self.skipTest("needs bash and git")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "repo"
            gate = root / "tools/ci/flake_exoneration.py"
            gate.parent.mkdir(parents=True)
            (root / "tools/scripts").mkdir()
            (root / "tools/scripts/keep.txt").write_text("x\n", encoding="utf-8")
            (root / ".shipyard").mkdir()
            (root / ".shipyard/config.toml").write_text("", encoding="utf-8")
            marker = Path(tmp) / "ran"

            def stub(label: str, code: int) -> str:
                return (f"import pathlib, sys\npathlib.Path({str(marker)!r}).write_text({label!r})\n"
                        f"sys.exit({code})\n")

            run = lambda *a: subprocess.run([git, "-C", str(root), *a], check=True,  # noqa: E731
                                            capture_output=True, text=True, encoding="utf-8")
            run("init", "-q")
            run("config", "user.email", "t@example.invalid")
            run("config", "user.name", "t")
            if base_has_gate:
                gate.write_text(stub("base", 0), encoding="utf-8")
            run("add", "-A")
            run("commit", "-q", "-m", "base")
            base = run("rev-parse", "HEAD").stdout.strip()
            # The group's tree carries a gate that would fail the run.
            gate.write_text(stub("group", 5), encoding="utf-8")
            env = dict(os.environ, GITHUB_EVENT_NAME="merge_group", RUNNER_OS="macOS",
                       MATRIX_KEY="macos", RUNNER_TEMP=tmp, GITHUB_REPOSITORY="o/r",
                       GITHUB_SHA=base, GITHUB_WORKSPACE=str(root), PULP_BUILD_DIR="build",
                       TRUSTED_BASE_SHA=base if base_sha is None else base_sha)
            script = ("set -euo pipefail\nctest_exit=8\nevidence_dir=e\nlabel_exclude=x\n"
                      "exclude=x\nctest_jobs=1\n" + self.snippet + 'echo "exit=$ctest_exit"\n')
            out = subprocess.run([bash, "-c", script], cwd=root, env=env,
                                 capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(out.returncode, 0, out.stderr)
            return out.stdout.strip().splitlines()[-1], marker.read_text(encoding="utf-8") if marker.exists() else ""

    def test_extracted_gate_judges_main_on_every_required_context(self) -> None:
        # The gate reads main's required contexts from .shipyard/config.toml
        # beside tools/; an extraction without it silently falls back to
        # `macos` alone and loosens the passing-main evidence.
        import shutil
        import subprocess
        bash, git = shutil.which("bash"), shutil.which("git")
        if not bash or not git or sys.platform == "win32":
            self.skipTest("needs bash and git")
        repo = HERE.parents[1]
        start = self.snippet.index("git archive ")
        archive = self.snippet[start:self.snippet.index("\n", start)].rstrip(" \\")
        archive = archive.replace("&& ", "").replace(" | tar -x -C \"$trusted_gate\"", "")
        paths = archive.split('"$TRUSTED_BASE_SHA"', 1)[1].split()
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp)
            for rel in paths:
                src = repo / rel
                target = dest / rel
                if src.is_dir():
                    shutil.copytree(src, target, ignore=shutil.ignore_patterns("__pycache__"))
                else:
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(src, target)
            probe = ("import sys; sys.path.insert(0, sys.argv[1]); import base_poison_detector as b; "
                     "print(sorted(b.required_contexts()))")
            extracted = subprocess.run([sys.executable, "-c", probe, str(dest / "tools/ci")],
                                       capture_output=True, text=True, encoding="utf-8", check=True)
            in_tree = subprocess.run([sys.executable, "-c", probe, str(repo / "tools/ci")],
                                     capture_output=True, text=True, encoding="utf-8", check=True)
        self.assertEqual(extracted.stdout, in_tree.stdout)
        self.assertGreater(in_tree.stdout.count(","), 1, "control: the tree requires several contexts")

    def test_gate_runs_from_the_base_commit(self) -> None:
        self.assertEqual(self._run(), ("exit=0", "base"))

    def test_negative_control_no_base_excuses_nothing(self) -> None:
        self.assertEqual(self._run(base_sha=""), ("exit=8", ""))

    def test_negative_control_base_without_the_gate_excuses_nothing(self) -> None:
        self.assertEqual(self._run(base_has_gate=False), ("exit=8", ""))


if __name__ == "__main__":
    unittest.main()
