#!/usr/bin/env python3
"""Tests for the postsubmit tier: .github/workflows/postsubmit.yml and
tools/ci/postsubmit.py.

The tier calls other workflows on a tip of main. A called workflow inherits the
caller's event, ref and github context, so the properties that keep it honest
are structural: every lane in tools/ci/postsubmit_tier.json is a real call of a
callable workflow, the caller grants what the called workflow declares, a
called workflow's concurrency group cannot collide with its own standalone
run, the run fits under the stale-run reaper, and the verdict reads every lane
from evidence that a skipped workflow cannot fake. The script tests cover the
rule that a skipped or cancelled lane is not green.
"""
from __future__ import annotations

import json
import pathlib
import re
import sys
import tempfile
import unittest

import yaml

ROOT = pathlib.Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github" / "workflows"
sys.path.insert(0, str(ROOT / "tools" / "ci"))

import base_poison_detector  # noqa: E402
import postsubmit  # noqa: E402

# GitHub's default job timeout, for a job that declares none.
DEFAULT_JOB_TIMEOUT = 360
# Minutes a postsubmit run may wait for a hosted runner before its longest
# lane starts. The reaper ages a run from its start, queue time included.
QUEUE_ALLOWANCE = 5


def load(name: str) -> dict:
    return yaml.safe_load((WORKFLOWS / name).read_text(encoding="utf-8"))


def triggers(workflow: dict) -> dict:
    # PyYAML reads the bare key `on` as the boolean True.
    on = workflow.get(True, workflow.get("on"))
    if isinstance(on, str):
        return {on: None}
    if isinstance(on, list):
        return {name: None for name in on}
    return on or {}


def reaper_cutoff() -> int:
    reaper = (WORKFLOWS / "stale-run-reaper.yml").read_text(encoding="utf-8")
    return int(re.search(r"github\.event\.inputs\.in_progress_max_minutes \|\| '(\d+)'", reaper).group(1))


def runs_on_push(job: dict) -> bool:
    """False for a job whose condition admits only events other than push."""
    condition = str(job.get("if", ""))
    if "||" in condition:
        return True  # an alternative may admit push; count the job
    only = re.findall(r"github\.event_name == '([a-z_]+)'", condition)
    return not only or "push" in only


class PostsubmitWorkflowTests(unittest.TestCase):
    def setUp(self):
        self.workflow = load("postsubmit.yml")
        self.jobs = self.workflow["jobs"]
        self.tier = postsubmit.load_tier()

    def test_triggers_are_main_pushes_a_backstop_cron_and_dispatch(self):
        on = triggers(self.workflow)
        self.assertEqual(set(on), {"push", "schedule", "workflow_dispatch"})
        self.assertEqual(on["push"], {"branches": ["main"]})
        # The tier never reports on a pull request or merge group, where it
        # could be mistaken for a gate.

    def test_pushes_coalesce_to_the_newest_tip(self):
        concurrency = self.workflow["concurrency"]
        self.assertIn("github.ref", concurrency["group"])
        # false keeps the executing run and lets GitHub replace an older
        # pending run with the newest; true would cancel a run that is nearly
        # done every time something merges.
        self.assertIs(concurrency["cancel-in-progress"], False)

    def test_select_is_fork_guarded_and_every_other_job_follows_it(self):
        self.assertIn("github.repository == vars.PULP_PRIMARY_REPO", self.jobs["select"]["if"])
        for name, job in self.jobs.items():
            if name == "select":
                continue
            with self.subTest(job=name):
                needs = job["needs"] if isinstance(job["needs"], list) else [job["needs"]]
                self.assertIn("select", needs)
                self.assertIn("needs.select.outputs.run == 'true'", job["if"])

    def test_every_lane_is_a_call_of_a_callable_workflow(self):
        for lane, config in self.tier["lanes"].items():
            with self.subTest(lane=lane):
                job = self.jobs.get(lane)
                self.assertIsNotNone(job, f"postsubmit.yml has no job {lane!r}")
                self.assertEqual(job["uses"], f"./.github/workflows/{config['workflow']}")
                called = load(config["workflow"])
                self.assertIn("workflow_call", triggers(called),
                              f"{config['workflow']} is not callable (no on: workflow_call)")

    def test_caller_grants_what_each_called_workflow_declares(self):
        rank = {"none": 0, "read": 1, "write": 2}
        for lane, config in self.tier["lanes"].items():
            called = load(config["workflow"])
            declared: dict[str, str] = {}
            for block in [called.get("permissions") or {}] + [
                    (job.get("permissions") or {}) for job in called["jobs"].values()]:
                if not isinstance(block, dict):
                    continue
                for scope, level in block.items():
                    if rank.get(level, 0) > rank.get(declared.get(scope, "none"), 0):
                        declared[scope] = level
            granted = self.jobs[lane].get("permissions") or {}
            for scope, level in declared.items():
                with self.subTest(lane=lane, scope=scope):
                    self.assertGreaterEqual(rank.get(granted.get(scope, "none"), 0), rank[level])

    def test_called_concurrency_cannot_collide_with_the_standalone_run(self):
        # A called workflow's github context is the caller's. A group built
        # only from github.ref is the same string for the caller's run and the
        # workflow's own scheduled run on main, so one cancels the other.
        for lane, config in self.tier["lanes"].items():
            with self.subTest(lane=lane):
                concurrency = load(config["workflow"]).get("concurrency")
                if concurrency is None:
                    continue
                group = concurrency["group"] if isinstance(concurrency, dict) else concurrency
                self.assertIn("github.workflow", group)

    def test_called_issue_reporting_is_off(self):
        # The called nightly files and closes its own tracking issue. A
        # postsubmit run is a different measurement and must leave it alone.
        nightly_call = triggers(load("nightly-full-build.yml")).get("workflow_call") or {}
        self.assertIn("report_issue", nightly_call.get("inputs") or {})
        self.assertIs(self.jobs["full-suite"]["with"]["report_issue"], False)

    def test_full_suite_is_judged_by_its_own_computed_result(self):
        # A called workflow whose every job was skipped still reports success,
        # so the verdict reads the result the full suite itself computed.
        nightly_call = triggers(load("nightly-full-build.yml")).get("workflow_call") or {}
        self.assertIn("result", nightly_call.get("outputs") or {})
        env = self.jobs["verdict"]["steps"][1]["env"]["FULL_SUITE"]
        self.assertIn("needs.full-suite.outputs.result || 'no-result'", env)

    def test_verdict_reads_every_lane_and_runs_after_failures(self):
        verdict = self.jobs["verdict"]
        self.assertEqual(set(verdict["needs"]), {"select", *self.tier["lanes"]})
        self.assertTrue(verdict["if"].startswith("always()"))
        run = verdict["steps"][1]["run"]
        env = verdict["steps"][1]["env"]
        self.assertEqual(set(re.findall(r'--lane "([a-z-]+)=', run)), set(self.tier["lanes"]))
        for lane in self.tier["lanes"]:
            self.assertIn(f"needs.{lane}.result", " ".join(env.values()))

    def test_run_fits_under_the_stale_run_reaper(self):
        # Lanes run in parallel and a lane's jobs run along its `needs`
        # chains, so the run lasts as long as the longest chain of any lane,
        # then the verdict. A reaped run is cancelled whole and leaves no
        # verdict.
        cutoff = reaper_cutoff()
        for lane, config in self.tier["lanes"].items():
            # A caller that passes report_issue: false switches off every job
            # gated on that input (the tracking-issue writer), so it adds no
            # time to this run.
            quiet = (self.jobs[lane].get("with") or {}).get("report_issue") is False
            jobs = {
                name: job
                for name, job in load(config["workflow"])["jobs"].items()
                if runs_on_push(job) and not (quiet and "inputs.report_issue" in str(job.get("if", "")))
            }

            def chain(name: str) -> int:
                job = jobs[name]
                needs = job.get("needs") or []
                needs = [needs] if isinstance(needs, str) else needs
                before = max((chain(need) for need in needs if need in jobs), default=0)
                return before + job.get("timeout-minutes", DEFAULT_JOB_TIMEOUT)

            for name in jobs:
                with self.subTest(lane=lane, job=name):
                    total = (self.jobs["select"]["timeout-minutes"] + QUEUE_ALLOWANCE + chain(name)
                             + self.jobs["verdict"]["timeout-minutes"])
                    self.assertLess(total, cutoff)

    def test_every_gating_lane_runs_something_on_push(self):
        # A called workflow whose every job is skipped reports success to the
        # caller, so a gating lane must have jobs that run on a push. A lane
        # that cannot also needs an output its own job computes.
        for lane, config in self.tier["lanes"].items():
            if not config["gates"]:
                continue
            with self.subTest(lane=lane):
                jobs = load(config["workflow"])["jobs"]
                self.assertTrue(any(runs_on_push(job) and "steps" in job and "uses" not in job
                                    for job in jobs.values()))

    def test_no_job_can_be_mistaken_for_a_required_context(self):
        # The base health detector and the merge queue read required contexts
        # by name. A postsubmit job must never carry one.
        required = set(base_poison_detector.required_contexts())
        self.assertIn("macos", required)  # control: the contract was read
        names = {job.get("name", key) for key, job in self.jobs.items()}
        for config in self.tier["lanes"].values():
            names |= {job.get("name", key) for key, job in load(config["workflow"])["jobs"].items()}
        self.assertFalse(names & required, names & required)


def compare_payload(chain: list[str], extra: dict[str, str] | None = None, status: str = "ahead",
                    total: int | None = None, merged: dict[str, str] | None = None) -> dict:
    """A compare payload: ``chain`` is first-parent order from base's child to
    head; ``extra`` maps a side commit to its parent (a merged PR's commits);
    ``merged`` maps a merge in ``chain`` to the side commit it merged, its
    second parent."""
    merged = merged or {}
    commits = []
    for index, sha in enumerate(chain):
        parents = [chain[index - 1] if index else "base"]
        if sha in merged:
            parents.append(merged[sha])
        commits.append({"sha": sha, "parents": [{"sha": p} for p in parents]})
    for sha, parent in (extra or {}).items():
        commits.append({"sha": sha, "parents": [{"sha": parent}]})
    return {"status": status, "commits": commits,
            "total_commits": len(commits) if total is None else total}


class SelectTests(unittest.TestCase):
    CADENCE = {"min_merges": 3, "max_hours": 6}
    LAST = {"sha": "base", "started_at": "2026-12-14T10:00:00Z"}

    def select(self, sha, now="2026-12-14T12:00:00Z", last=LAST, compare=None, event="push"):
        return postsubmit.select(event, sha, now, last, compare, self.CADENCE)[0]

    def test_first_run_and_dispatch_always_run(self):
        self.assertTrue(self.select("x", last=None))
        self.assertTrue(self.select("base", event="workflow_dispatch"))

    def test_the_last_tested_commit_is_never_retested(self):
        self.assertFalse(self.select("base", now="2026-12-15T12:00:00Z"))

    def test_counts_first_parent_merges_not_pr_commits(self):
        # Two merges, each bringing side commits: 2 merges, under 3.
        compare = compare_payload(["m1", "m2"], {"pr1": "base", "pr2": "pr1", "pr3": "m1"},
                                  merged={"m1": "pr2", "m2": "pr3"})
        self.assertEqual(postsubmit.first_parent_merges(compare, "m2", "base"), 2)
        self.assertFalse(self.select("m2", compare=compare))
        compare = compare_payload(["m1", "m2", "m3"], {"pr1": "base", "pr2": "base", "pr3": "base"},
                                  merged={"m1": "pr1", "m2": "pr2", "m3": "pr3"})
        self.assertTrue(self.select("m3", compare=compare))

    def test_linear_commits_on_the_chain_are_not_merges(self):
        # Direct pushes (one parent) do not count; only the two merge commits do.
        compare = {"status": "ahead", "total_commits": 4, "commits": [
            {"sha": "l1", "parents": [{"sha": "base"}]},
            {"sha": "m1", "parents": [{"sha": "l1"}, {"sha": "side"}]},
            {"sha": "l2", "parents": [{"sha": "m1"}]},
            {"sha": "m2", "parents": [{"sha": "l2"}, {"sha": "side2"}]}]}
        self.assertEqual(postsubmit.first_parent_merges(compare, "m2", "base"), 2)
        linear = {"status": "ahead", "total_commits": 20, "commits": [
            {"sha": f"c{i}", "parents": [{"sha": "base" if i == 0 else f"c{i-1}"}]} for i in range(20)]}
        self.assertEqual(postsubmit.first_parent_merges(linear, "c19", "base"), 0)
        self.assertFalse(self.select("c19", compare=linear))

    def test_hours_since_the_last_run_started_trigger_a_run(self):
        compare = compare_payload(["m1"])
        self.assertFalse(self.select("m1", now="2026-12-14T15:59:00Z", compare=compare))
        self.assertTrue(self.select("m1", now="2026-12-14T16:00:00Z", compare=compare))

    def test_an_uncountable_window_runs(self):
        for compare in (compare_payload(["m1"], status="diverged"),
                        compare_payload(["m1"], total=300),  # truncated
                        {}):
            with self.subTest(compare=compare):
                self.assertTrue(self.select("m1", compare=compare))

    def test_cli_prints_outputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            last = pathlib.Path(tmp) / "last.json"
            cmp_path = pathlib.Path(tmp) / "compare.json"
            last.write_text(json.dumps(self.LAST), encoding="utf-8")
            cmp_path.write_text(json.dumps(compare_payload(["m1"])), encoding="utf-8")
            self.assertEqual(postsubmit.main(["select", "--event", "push", "--sha", "m1",
                                              "--now", "2026-12-14T11:00:00Z", "--last-run", str(last),
                                              "--compare", str(cmp_path)]), 0)

    def test_checked_in_cadence_is_20_merges_or_6_hours(self):
        self.assertEqual(postsubmit.load_tier()["cadence"], {"min_merges": 20, "max_hours": 6})


class VerdictTests(unittest.TestCase):
    TIER = {"schema_version": 1, "cadence": {"min_merges": 20, "max_hours": 6}, "lanes": {
        "full-suite": {"gates": True, "workflow": "x.yml"},
        "sanitizers": {"gates": True, "workflow": "y.yml"},
        "advisory": {"gates": False, "workflow": "z.yml"},
    }}

    def test_all_gating_lanes_success_is_green(self):
        result = postsubmit.verdict("s", "u", {"full-suite": "success", "sanitizers": "success",
                                               "advisory": "failure"}, self.TIER)
        self.assertTrue(result["green"])
        self.assertEqual(result["not_green"], [])

    def test_skipped_cancelled_or_unreported_lane_is_not_green(self):
        for outcome in ("skipped", "cancelled", "failure", "no-result", ""):
            with self.subTest(outcome=outcome):
                result = postsubmit.verdict("s", "u", {"full-suite": "success", "sanitizers": outcome,
                                                       "advisory": "success"}, self.TIER)
                self.assertFalse(result["green"])
                self.assertEqual(result["not_green"], ["sanitizers"])

    def test_lane_set_must_match_the_tier(self):
        with self.assertRaises(ValueError):
            postsubmit.verdict("s", "u", {"full-suite": "success"}, self.TIER)
        with self.assertRaises(ValueError):
            postsubmit.verdict("s", "u", {"full-suite": "success", "sanitizers": "success",
                                          "advisory": "success", "extra": "success"}, self.TIER)

    def test_cli_writes_json_and_exits_by_verdict(self):
        with tempfile.TemporaryDirectory() as tmp:
            tier = pathlib.Path(tmp) / "tier.json"
            tier.write_text(json.dumps(self.TIER), encoding="utf-8")
            out = pathlib.Path(tmp) / "v.json"
            base = ["verdict", "--sha", "s", "--run-url", "u", "--tier", str(tier), "--out", str(out),
                    "--lane", "full-suite=success", "--lane", "advisory=failure"]
            self.assertEqual(postsubmit.main(base + ["--lane", "sanitizers=success"]), 0)
            self.assertTrue(json.loads(out.read_text(encoding="utf-8"))["green"])
            self.assertEqual(postsubmit.main(base + ["--lane", "sanitizers=skipped"]), 1)
            self.assertFalse(json.loads(out.read_text(encoding="utf-8"))["green"])

    def test_checked_in_tier_gates_on_something(self):
        tier = postsubmit.load_tier()
        self.assertTrue(any(lane["gates"] for lane in tier["lanes"].values()))
        for name, lane in tier["lanes"].items():
            if not lane["gates"]:
                self.assertTrue(lane.get("why_not_gating"), f"{name} does not gate and says no reason")

    def test_tier_schema_is_enforced(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = pathlib.Path(tmp) / "tier.json"
            cadence = {"min_merges": 20, "max_hours": 6}
            for doc in ({"schema_version": 2, "cadence": cadence, "lanes": {"a": {"gates": True}}},
                        {"schema_version": 1, "cadence": cadence, "lanes": {}},
                        {"schema_version": 1, "cadence": cadence, "lanes": {"a": {"gates": "yes"}}},
                        {"schema_version": 1, "cadence": cadence, "lanes": {"a": {"gates": False}}},
                        {"schema_version": 1, "lanes": {"a": {"gates": True}}},
                        {"schema_version": 1, "cadence": {"min_merges": 0, "max_hours": 6},
                         "lanes": {"a": {"gates": True}}}):
                bad.write_text(json.dumps(doc), encoding="utf-8")
                with self.subTest(doc=doc), self.assertRaises(ValueError):
                    postsubmit.load_tier(bad)


if __name__ == "__main__":
    unittest.main()
