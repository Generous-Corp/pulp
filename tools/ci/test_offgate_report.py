#!/usr/bin/env python3
"""Tests for the off-gate report: issue planning, manifest schema, heartbeat, wiring."""
from __future__ import annotations

import contextlib
import copy
import datetime as dt
import io
import json
import pathlib
import re
import sys
import unittest


HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
import offgate_report as og  # noqa: E402

FIXTURES = HERE / "fixtures" / "offgate"
WORKFLOWS = ROOT / ".github" / "workflows"


def load(name: str) -> dict:
    return json.loads((FIXTURES / name).read_text(encoding="utf-8"))


def job_block(workflow: str, job: str) -> str:
    """The text of one top-level job (two-space indent) of a workflow file."""
    text = (WORKFLOWS / workflow).read_text(encoding="utf-8").split("\njobs:\n", 1)[1]
    parts = re.split(r"(?m)^  ([A-Za-z0-9_-]+):\n", text)
    names = parts[1::2]
    bodies = parts[2::2]
    assert job in names, f"{workflow} has no job {job}"
    return bodies[names.index(job)]


def ops(result: dict) -> list[str]:
    return [a["op"] for a in result["actions"]]


class PlanTests(unittest.TestCase):
    def plan_fixture(self, name: str) -> dict:
        fixture = load(name)
        return og.plan(fixture["input"], fixture["open_issues"])

    def test_first_red_opens_one_issue_with_labels(self):
        result = self.plan_fixture("first_red_opens_issue.json")
        self.assertEqual(ops(result), ["ensure_labels", "create"])
        create = result["actions"][1]
        self.assertEqual(create["title"], "off-gate red: dsp-throughput-bench")
        self.assertEqual(create["labels"], ["ci-offgate", "severity:advisory", "area:dsp"])
        self.assertIn("actions/runs/101", create["body"])
        self.assertIn("2222222222222222222222222222222222222222", create["body"])
        self.assertIn("step `Run benchmark`", create["body"])
        for section in ("## Lane", "## First red", "## History", "## Reproduce locally", "## Pick up"):
            self.assertIn(section, create["body"])
        self.assertIn("`dsp-throughput-bench.yml`, job `offgate-report`", create["body"])
        self.assertIn("compare/1111111111111111111111111111111111111111...2222222222222222222222222222222222222222", create["body"])
        self.assertIn("git log --oneline 111111111111..222222222222", create["body"])
        self.assertIn("##[error]Process completed", create["body"])
        self.assertIn("repair-claim", create["body"])
        self.assertIn("closes this issue", create["body"])
        self.assertIn("cmake --build build --target pulp-dsp-throughput-benchmark", create["body"])
        ensure = result["actions"][0]
        self.assertEqual(ensure["labels"], create["labels"])

    def test_second_red_comments_on_the_open_issue_and_opens_nothing(self):
        result = self.plan_fixture("second_red_comments.json")
        self.assertEqual(ops(result), ["comment"])
        self.assertEqual(result["actions"][0]["number"], 42)
        self.assertIn("cancelled", result["actions"][0]["body"])

    def test_green_comments_and_closes(self):
        result = self.plan_fixture("green_closes.json")
        self.assertEqual(ops(result), ["comment", "close"])
        self.assertEqual({a["number"] for a in result["actions"]}, {42})

    def test_a_branch_ref_writes_nothing_even_for_red_and_green(self):
        fixture = load("branch_ref_writes_nothing.json")
        for conclusion in ("failure", "success"):
            fixture["input"]["conclusion"] = conclusion
            result = og.plan(fixture["input"], fixture["open_issues"])
            self.assertEqual(result["actions"], [])
            self.assertFalse(result["writes"])
            self.assertIn("main-only", result["reason"])

    def test_pull_request_ref_writes_nothing(self):
        fixture = load("first_red_opens_issue.json")
        fixture["input"]["ref"] = "refs/pull/9/merge"
        self.assertEqual(og.plan(fixture["input"], fixture["open_issues"])["actions"], [])

    def test_report_issue_false_writes_nothing_on_main(self):
        fixture = load("first_red_opens_issue.json")
        fixture["input"]["report_issue"] = False
        self.assertEqual(og.plan(fixture["input"], fixture["open_issues"])["actions"], [])

    def test_gate_does_not_read_the_event_name(self):
        fixture = load("first_red_opens_issue.json")
        fixture["input"]["event_name"] = "workflow_dispatch"
        self.assertEqual(ops(og.plan(fixture["input"], fixture["open_issues"])), ["ensure_labels", "create"])

    def test_a_run_already_recorded_on_the_issue_is_not_commented_twice(self):
        fixture = load("second_red_comments.json")
        marker = og.MARKER.format(url=fixture["input"]["run_url"], conclusion=fixture["input"]["conclusion"])
        fixture["input"]["known_text"] = "earlier comment\n" + marker
        result = og.plan(fixture["input"], fixture["open_issues"])
        self.assertEqual(result["actions"], [])
        self.assertIn("already recorded", result["reason"])

    def test_without_an_area_no_area_label_is_added(self):
        self.assertEqual(og.issue_labels("release", "linux"), ["ci-offgate", "severity:release", "PARKED/linux"])

    def test_log_excerpt_stops_at_the_first_error_keeps_30_lines_and_masks_tokens(self):
        rows = [f"2026-12-14T07:00:{i % 60:02d}.0000000Z line {i}" for i in range(100)]
        rows[60] = "2026-12-14T07:01:00.0000000Z ##[error]fail ghp_" + "a" * 36 + " Authorization: Bearer abcdefghijklmnopqrstuv"
        rows[70] = "after the error"
        text = og.excerpt_from_log("\n".join(rows))
        lines = text.splitlines()
        self.assertEqual(len(lines), 30)
        self.assertTrue(lines[-1].startswith("##[error]fail"))
        self.assertNotIn("ghp_", text)
        self.assertNotIn("abcdefghijklmnopqrstuv", text)
        self.assertNotIn("after the error", text)
        self.assertNotIn("2026-12-14T", text)

    def test_cancelled_and_startup_failure_are_red(self):
        for conclusion in ("cancelled", "startup_failure", "timed_out", "missing", "failure"):
            self.assertEqual(og.classify(conclusion), "red", conclusion)

    def test_skipped_and_empty_are_noops(self):
        fixture = load("second_red_comments.json")
        for conclusion in ("skipped", "", "neutral"):
            fixture["input"]["conclusion"] = conclusion
            self.assertEqual(og.plan(fixture["input"], fixture["open_issues"])["actions"], [])

    def test_green_with_no_open_issue_writes_nothing(self):
        fixture = load("green_closes.json")
        self.assertEqual(og.plan(fixture["input"], [])["actions"], [])

    def test_non_macos_lane_gets_a_parked_label(self):
        fixture = load("first_red_opens_issue.json")
        fixture["input"].update(platform="Windows", severity="main-broken")
        create = og.plan(fixture["input"], [])["actions"][1]
        self.assertEqual(create["labels"], ["ci-offgate", "severity:main-broken", "area:dsp", "PARKED/windows"])

    def test_a_pull_request_titled_like_the_lane_is_not_the_tracker(self):
        fixture = load("second_red_comments.json")
        for issue in fixture["open_issues"]:
            issue["pull_request"] = {}
        self.assertEqual(ops(og.plan(fixture["input"], fixture["open_issues"])), ["ensure_labels", "create"])

    def test_a_same_title_issue_from_an_ordinary_user_is_never_written_to(self):
        title = "off-gate red: dsp-throughput-bench"
        stranger = {"number": 3, "title": title, "user": {"login": "someone"}, "labels": [{"name": "ci-offgate"}]}
        unattributed = {"number": 4, "title": title, "labels": [{"name": "ci-offgate"}]}
        for kind, name in (("red", "second_red_comments.json"), ("green", "green_closes.json")):
            fixture = load(name)
            fixture["open_issues"] = [stranger, unattributed]
            result = og.plan(fixture["input"], fixture["open_issues"])
            with self.subTest(kind=kind):
                self.assertNotIn("comment", ops(result))
                self.assertNotIn("close", ops(result))
                if kind == "red":
                    self.assertEqual(ops(result), ["ensure_labels", "create"])
        fixture = load("second_red_comments.json")
        fixture["open_issues"].insert(0, stranger)
        # The real tracker is still found behind the impostor, which has the lower number.
        stranger["number"] = 1
        self.assertEqual(og.plan(fixture["input"], fixture["open_issues"])["actions"][0]["number"], 42)

    def test_duplicates_resolve_to_the_oldest_issue(self):
        fixture = load("second_red_comments.json")
        fixture["open_issues"].append({"user": {"login": "github-actions[bot]"}, "number": 5, "title": "off-gate red: dsp-throughput-bench"})
        self.assertEqual(og.plan(fixture["input"], fixture["open_issues"])["actions"][0]["number"], 5)


class ApplyTests(unittest.TestCase):
    class FailingApi:
        def call(self, *args, **kwargs):
            raise OSError("boom")

    def test_failed_writes_are_warnings_not_exceptions(self):
        actions = og.plan(load("first_red_opens_issue.json")["input"], [])["actions"]
        warnings = og.apply(actions, self.FailingApi())
        self.assertEqual(len(warnings), 2)

    def test_dry_run_cli_prints_the_plan(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            og.main(["plan", str(FIXTURES / "green_closes.json")])
        self.assertEqual([a["op"] for a in json.loads(out.getvalue())["actions"]], ["comment", "close"])


class ConclusionForTests(unittest.TestCase):
    JOBS = [{"name": "Linux ARM64 build + test", "conclusion": "failure"}, {"name": "Windows build + test", "conclusion": "success"}]

    def test_whole_run_conclusion_without_watch_job(self):
        self.assertEqual(og.conclusion_for("failure", self.JOBS), "failure")

    def test_watch_job_isolates_one_leg_of_a_mixed_run(self):
        self.assertEqual(og.conclusion_for("failure", self.JOBS, "Windows"), "success")
        self.assertEqual(og.conclusion_for("failure", self.JOBS, "Linux ARM64"), "failure")

    def test_a_watch_job_that_matched_nothing_is_no_verdict(self):
        self.assertEqual(og.conclusion_for("failure", self.JOBS, "Android"), "")


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self.good = load("heartbeat_stale.json")["manifest"]

    def test_the_sample_manifest_is_valid(self):
        self.assertEqual(og.validate_manifest(self.good), [])

    def test_checked_in_manifest_is_valid(self):
        self.assertEqual(og.validate_manifest(json.loads(og.MANIFEST.read_text(encoding="utf-8"))), [])

    def test_schema_violations_are_reported(self):
        cases = {
            "schema": lambda d: d.update(schema=2),
            "severity": lambda d: d["lanes"][0].update(severity="urgent"),
            "max_hours": lambda d: d["lanes"][0].update(max_hours=0),
            "bool hours": lambda d: d["lanes"][0].update(max_hours=True),
            "workflow path": lambda d: d["lanes"][0].update(workflow=".github/workflows/x.yml"),
            "area missing": lambda d: d["lanes"][0].pop("area"),
            "area shape": lambda d: d["lanes"][0].update(area="Needs Owner"),
            "unknown key": lambda d: d["lanes"][0].update(cron="x"),
            "missing key": lambda d: d["lanes"][0].pop("job"),
            "duplicate lane": lambda d: d["lanes"].append(copy.deepcopy(d["lanes"][0])),
        }
        for name, mutate in cases.items():
            bad = copy.deepcopy(self.good)
            mutate(bad)
            self.assertTrue(og.validate_manifest(bad), name)

    def test_a_lane_run_only_by_hand_may_have_null_max_hours_and_is_never_stale(self):
        manual = copy.deepcopy(self.good)
        manual["lanes"][0]["max_hours"] = None
        self.assertEqual(og.validate_manifest(manual), [])
        now = dt.datetime(2030, 1, 1, tzinfo=dt.timezone.utc)
        self.assertEqual(og.stale_lanes(manual["lanes"][:1], {manual["lanes"][0]["workflow"]: None}, now), [])

    def test_every_lane_names_a_real_workflow_job_that_calls_the_report(self):
        for lane in json.loads(og.MANIFEST.read_text(encoding="utf-8"))["lanes"]:
            if lane["job"] is None:
                continue
            job = job_block(lane["workflow"], lane["job"])
            self.assertIn("uses: ./.github/workflows/offgate-report.yml", job, lane["lane"])
            self.assertIn(f"lane: {lane['lane']}\n", job)
            self.assertIn(f"severity: {lane['severity']}\n", job)

    def test_an_empty_manifest_is_valid_until_a_lane_moves_off_the_gate(self):
        self.assertEqual(og.validate_manifest({"schema": 1, "lanes": []}), [])


class HeartbeatTests(unittest.TestCase):
    def test_stale_and_missing_lanes_are_flagged_and_fresh_ones_are_not(self):
        recorded = load("heartbeat_stale.json")
        manifest = recorded["manifest"]["lanes"]
        now = dt.datetime.fromisoformat(recorded["now"].replace("Z", "+00:00"))
        stale = {s["lane"]["lane"]: s["detail"] for s in og.stale_lanes(manifest, recorded["latest_run"], now)}
        self.assertEqual(set(stale), {"weekly-bench", "weekly-audit"})
        self.assertIn("no run", stale["weekly-audit"])
        self.assertIn("expected every 192h", stale["weekly-bench"])

    def test_heartbeat_cli_dry_run_plans_creates_for_stale_lanes_only(self):
        import tempfile

        recorded = load("heartbeat_stale.json")
        with tempfile.TemporaryDirectory() as tmp:
            manifest = pathlib.Path(tmp) / "lanes.json"
            manifest.write_text(json.dumps(recorded["manifest"]), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                og.main(["heartbeat", "--manifest", str(manifest), "--fixture", str(FIXTURES / "heartbeat_stale.json")])
        stale = json.loads(out.getvalue())["stale"]
        self.assertEqual({s["lane"] for s in stale}, {"weekly-bench", "weekly-audit"})
        self.assertTrue(all(s["ops"] == ["ensure_labels", "create"] for s in stale))
        observed = {o["lane"]: o["ops"] for o in json.loads(out.getvalue())["observed"]}
        self.assertEqual(observed["observed-red"], ["ensure_labels", "create"])
        self.assertEqual(observed["observed-green"], ["comment", "close"])

    def test_a_stale_lane_whose_newest_completed_run_is_green_keeps_its_missing_run_issue(self):
        import tempfile

        recorded = load("heartbeat_stale.json")
        recorded["manifest"]["lanes"].append(
            {"lane": "stale-green", "workflow": "stale-green.yml", "job": None, "severity": "advisory",
             "platform": "macos", "area": "ci", "max_hours": 48})
        recorded["latest_run"]["stale-green.yml"] = "2026-12-10T00:00:00Z"
        recorded["completed"]["stale-green.yml"] = {
            "conclusion": "success", "run_url": "https://github.com/Generous-Corp/pulp/actions/runs/9",
            "sha": "5555555555555555555555555555555555555555", "jobs": []}
        with tempfile.TemporaryDirectory() as tmp:
            manifest = pathlib.Path(tmp) / "lanes.json"
            manifest.write_text(json.dumps(recorded["manifest"]), encoding="utf-8")
            fixture = pathlib.Path(tmp) / "recorded.json"
            fixture.write_text(json.dumps(recorded), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                og.main(["heartbeat", "--manifest", str(manifest), "--fixture", str(fixture)])
        report = json.loads(out.getvalue())
        stale = {s["lane"]: s["ops"] for s in report["stale"]}
        self.assertEqual(stale["stale-green"], ["ensure_labels", "create"])
        self.assertNotIn("stale-green", {o["lane"] for o in report["observed"]})


class ScheduledLaneHeartbeatTests(unittest.TestCase):
    """A lane with `event: schedule` is held to its scheduled runs alone."""

    def setUp(self):
        self.recorded = load("heartbeat_scheduled.json")
        self.lanes = self.recorded["manifest"]["lanes"]
        self.now = dt.datetime.fromisoformat(self.recorded["now"].replace("Z", "+00:00"))

    def test_a_fresh_manual_dispatch_does_not_reset_a_stopped_schedule(self):
        stale = {s["lane"]["lane"]: s["detail"] for s in og.stale_lanes(self.lanes, self.recorded["latest_run"], self.now)}
        self.assertEqual(set(stale), {"sched-stopped"})
        self.assertIn("schedule run of sched-stopped.yml", stale["sched-stopped"])
        # Control: judged by the workflow's newest run of ANY event, the same lane looks fresh.
        any_event = [{k: v for k, v in lane.items() if k != "event"} for lane in self.lanes]
        self.assertEqual(og.stale_lanes(any_event[:1], self.recorded["latest_run"], self.now), [])

    def test_a_red_scheduled_run_with_no_tracker_is_filed_by_the_heartbeat(self):
        failed = {f["lane"]["lane"] for f in og.failed_event_lanes(self.lanes, self.recorded["latest_conclusion"])}
        self.assertEqual(failed, {"sched-red", "sched-red-filed"})
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            manifest = pathlib.Path(tmp) / "lanes.json"
            manifest.write_text(json.dumps(self.recorded["manifest"]), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                og.main(["heartbeat", "--manifest", str(manifest), "--fixture", str(FIXTURES / "heartbeat_scheduled.json")])
        reported = {r["lane"]: r["ops"] for r in json.loads(out.getvalue())["stale"]}
        # stopped schedule and unfiled red run create; an already-filed red run and a green one do not.
        self.assertEqual(set(reported), {"sched-stopped", "sched-red"})
        self.assertTrue(all(ops == ["ensure_labels", "create"] for ops in reported.values()))

    def test_event_must_be_a_non_empty_string(self):
        bad = copy.deepcopy(self.recorded["manifest"])
        bad["lanes"][0]["event"] = ""
        self.assertTrue(og.validate_manifest(bad))
        self.assertEqual(og.validate_manifest(self.recorded["manifest"]), [])

    def test_the_sanitizer_lane_is_scheduled_and_its_report_never_gets_an_empty_conclusion(self):
        lane = next(l for l in json.loads(og.MANIFEST.read_text(encoding="utf-8"))["lanes"] if l["lane"] == "sanitizers-nightly")
        self.assertEqual(lane["event"], "schedule")
        job = job_block("sanitizers.yml", "offgate-report")
        self.assertIn("conclusion: ${{ needs.verdict.outputs.conclusion || needs.verdict.result }}", job)
        # A failed or cancelled verdict job reports through its own result.
        self.assertEqual(og.classify("failure"), "red")
        self.assertEqual(og.classify("cancelled"), "red")


class FakeHeartbeatApi:
    """Stands in for the GitHub API: a fresh manual run and an old red scheduled run."""

    calls: list = []
    empty = False

    def __init__(self, *_args, **_kwargs):
        pass

    def call(self, method, path, body=None, query=None):
        FakeHeartbeatApi.calls.append((method, path, body, query))
        if method == "GET" and path.endswith("/runs"):
            # Date the runs relative to now so they stay inside the lane's max_hours on any day.
            now = dt.datetime.now(dt.timezone.utc)  # clock-ok: cmd_heartbeat reads the real clock
            failed_at = (now - dt.timedelta(hours=2)).strftime("%Y-%m-%dT%H:%M:%SZ")
            passed_at = (now - dt.timedelta(hours=1)).strftime("%Y-%m-%dT%H:%M:%SZ")
            if self.empty:
                return {"workflow_runs": []}
            if (query or {}).get("event") == "schedule":
                return {"workflow_runs": [{"created_at": failed_at, "conclusion": "failure",
                                           "head_sha": "a" * 40, "html_url": "https://example.test/runs/7"}]}
            return {"workflow_runs": [{"created_at": passed_at, "conclusion": "success",
                                       "head_sha": "b" * 40, "html_url": "https://example.test/runs/9"}]}
        return None

    def open_offgate_issues(self):
        return []


class LiveHeartbeatWiringTests(unittest.TestCase):
    """The non-fixture heartbeat: request parameters and the resulting issue write."""

    def run_heartbeat(self):
        import tempfile
        lane = {"lane": "sched-live", "workflow": "sched-live.yml", "job": "offgate-report",
                "severity": "main-broken", "platform": "any", "area": "ci", "max_hours": 48, "event": "schedule"}
        FakeHeartbeatApi.calls = []
        real = og.Api
        og.Api = FakeHeartbeatApi
        try:
            with tempfile.TemporaryDirectory() as tmp:
                manifest = pathlib.Path(tmp) / "lanes.json"
                manifest.write_text(json.dumps({"schema": 1, "lanes": [lane]}), encoding="utf-8")
                env = {"GITHUB_REPOSITORY": "o/r", "GITHUB_TOKEN": "t", "GITHUB_REF": og.MAIN_REF,
                       "GITHUB_SHA": "c" * 40, "GITHUB_SERVER_URL": "https://example.test"}
                with contextlib.redirect_stdout(io.StringIO()):
                    og.cmd_heartbeat(env, manifest, None)
        finally:
            og.Api = real
        return FakeHeartbeatApi.calls

    def test_queries_only_scheduled_runs_and_files_the_failed_run_identity(self):
        calls = self.run_heartbeat()
        reads = [c for c in calls if c[0] == "GET" and c[1].endswith("/runs")]
        self.assertEqual(len(reads), 1)
        self.assertEqual(reads[0][3]["event"], "schedule")
        self.assertEqual(reads[0][3]["branch"], "main")
        creates = [c for c in calls if c[0] == "POST" and c[1] == "/issues"]
        self.assertEqual(len(creates), 1)
        body = creates[0][2]["body"]
        self.assertIn("`" + "a" * 40 + "`", body)  # the failed run's head, not the heartbeat's GITHUB_SHA
        self.assertIn("https://example.test/runs/7", body)  # the failed run, not the workflow listing
        self.assertIn("concluded failure", body)
        self.assertNotIn("c" * 40, body)

    def test_a_missing_run_is_not_attributed_to_the_heartbeat_commit(self):
        FakeHeartbeatApi.empty = True
        try:
            calls = self.run_heartbeat()
        finally:
            FakeHeartbeatApi.empty = False
        body = next(c for c in calls if c[0] == "POST" and c[1] == "/issues")[2]["body"]
        self.assertIn("Head: `unknown`", body)
        self.assertNotIn("c" * 40, body)


class TrackerStateTrustTests(unittest.TestCase):
    """Only the reporter's own final-line markers count as recorded state."""

    def marker(self):
        return og.MARKER.format(url="https://example.test/actions/workflows/w.yml", conclusion="missing")

    def test_an_ordinary_comment_or_a_quoted_marker_is_not_recorded_state(self):
        issue = {"user": {"login": "github-actions[bot]"}, "body": "tracker body"}
        marker = self.marker()
        comments = [
            {"user": {"login": "mallory"}, "body": "hi\n" + marker},
            {"user": {"login": "github-actions[bot]"}, "body": "```\n" + marker + "\n```\n\ntrailing text"},
        ]
        self.assertEqual(og.recorded_markers(issue, comments), "")
        comments.append({"user": {"login": "github-actions[bot]"}, "body": "Red: x\n" + marker})
        self.assertEqual(og.recorded_markers(issue, comments), marker)

    def test_the_created_issue_records_its_marker_on_the_last_line(self):
        inp = load("first_red_opens_issue.json")["input"]
        body = og.create_body(inp)
        issue = {"user": {"login": "github-actions[bot]"}, "body": body}
        self.assertEqual(og.recorded_markers(issue, []),
                         og.MARKER.format(url=inp["run_url"], conclusion=inp["conclusion"]))

    def test_a_green_comment_without_its_close_is_retried_but_not_recommented(self):
        fixture = load("green_closes.json")
        marker = og.MARKER.format(url=fixture["input"]["run_url"], conclusion=fixture["input"]["conclusion"])
        fixture["input"]["known_text"] = marker
        result = og.plan(fixture["input"], fixture["open_issues"])
        self.assertEqual(ops(result), ["close"])
        fixture["open_issues"] = []
        self.assertEqual(og.plan(fixture["input"], fixture["open_issues"])["actions"], [])


REAL_API = og.Api


class LiveTrackerApi:
    """A fake API for the live heartbeat: configurable runs, comments and jobs."""

    def __init__(self, runs, comments=(), jobs=(), issues=()):
        self.runs, self.comments, self.jobs, self.issues = runs, list(comments), list(jobs), list(issues)
        self.calls = []

    def call(self, method, path, body=None, query=None):
        self.calls.append((method, path, body, query))
        if method == "GET" and path.endswith("/runs"):
            return {"workflow_runs": self.runs}
        if method == "GET" and path.endswith("/comments"):
            return self.comments
        if method == "GET" and path.endswith("/jobs"):
            return {"jobs": self.jobs}
        return None

    def open_offgate_issues(self):
        return self.issues

    def last_green(self, *_args, **_kwargs):
        return {}

    def _context_from_jobs(self, jobs, watch_job=""):
        return REAL_API("o/r", "t")._context_from_jobs(jobs, watch_job)


def run_live_heartbeat(lane, api):
    import tempfile
    real = og.Api
    og.Api = lambda *_a, **_k: api
    try:
        with tempfile.TemporaryDirectory() as tmp:
            manifest = pathlib.Path(tmp) / "lanes.json"
            manifest.write_text(json.dumps({"schema": 1, "lanes": [lane]}), encoding="utf-8")
            env = {"GITHUB_REPOSITORY": "o/r", "GITHUB_TOKEN": "t", "GITHUB_REF": og.MAIN_REF,
                   "GITHUB_SERVER_URL": "https://example.test"}
            with contextlib.redirect_stdout(io.StringIO()):
                og.cmd_heartbeat(env, manifest, None)
    finally:
        og.Api = real
    return api.calls


class LiveTrackerStateTests(unittest.TestCase):
    TRACKER = {"number": 5, "title": og.issue_title("hb"), "user": {"login": "github-actions[bot]"}, "body": "open"}

    def test_an_ordinary_comment_cannot_suppress_a_missing_run_update(self):
        lane = {"lane": "hb", "workflow": "hb.yml", "job": "offgate-report", "severity": "advisory",
                "platform": "any", "area": "ci", "max_hours": 48}
        marker = og.MARKER.format(url="https://example.test/o/r/actions/workflows/hb.yml#last-run-none", conclusion="missing")
        for author, expect_comment in (("mallory", True), ("github-actions[bot]", False)):
            api = LiveTrackerApi([], comments=[{"user": {"login": author}, "body": "recorded\n" + marker}],
                                 issues=[self.TRACKER])
            calls = run_live_heartbeat(lane, api)
            posted = [c for c in calls if c[0] == "POST" and c[1] == "/issues/5/comments"]
            self.assertEqual(bool(posted), expect_comment, author)

    def test_a_replacement_in_progress_keeps_the_issue_open_until_it_finishes_green(self):
        lane = {"lane": "hb", "workflow": "hb.yml", "job": None, "severity": "advisory",
                "platform": "any", "area": "ci", "max_hours": 48}
        fresh = dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")  # clock-ok: cmd_heartbeat reads the real clock; the run is made fresh relative to it
        running = {"id": 20, "status": "in_progress", "conclusion": None, "created_at": fresh,
                   "head_sha": "a" * 40, "html_url": "https://example.test/runs/20"}
        calls = run_live_heartbeat(lane, LiveTrackerApi([running], issues=[self.TRACKER]))
        self.assertEqual([c for c in calls if c[0] in ("POST", "PATCH")], [])
        # Control: the same run, finished green, closes the tracker.
        done = dict(running, status="completed", conclusion="success")
        calls = run_live_heartbeat(lane, LiveTrackerApi([done], issues=[self.TRACKER]))
        self.assertTrue([c for c in calls if c[0] == "PATCH" and c[1] == "/issues/5"])
        # Only the newest run is read: no separate completed-run query can return an older green.
        runs_reads = [c for c in calls if c[0] == "GET" and c[1].endswith("/runs")]
        self.assertEqual(len(runs_reads), 1)
        self.assertNotIn("status", runs_reads[0][3])

    def test_the_in_progress_fixture_run_does_not_observe_an_older_completed_run(self):
        import tempfile
        recorded = load("heartbeat_stale.json")
        recorded["latest_run_identity"] = {"observed-green.yml": {"id": 20, "status": "in_progress"}}
        recorded["completed"]["observed-green.yml"]["id"] = 10
        with tempfile.TemporaryDirectory() as tmp:
            manifest = pathlib.Path(tmp) / "lanes.json"
            manifest.write_text(json.dumps(recorded["manifest"]), encoding="utf-8")
            fixture = pathlib.Path(tmp) / "recorded.json"
            fixture.write_text(json.dumps(recorded), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                og.main(["heartbeat", "--manifest", str(manifest), "--fixture", str(fixture)])
        self.assertNotIn("observed-green", {o["lane"] for o in json.loads(out.getvalue())["observed"]})


class ReproRenderingTests(unittest.TestCase):
    def base(self, repro):
        return dict(load("first_red_opens_issue.json")["input"], repro=repro, excerpt="")

    def section(self, body):
        lines = body.splitlines()
        i = lines.index("## Reproduce locally")
        return lines, i + 2

    def test_a_repro_with_backticks_cannot_close_the_fence(self):
        repro = "make x\n```\n[click](https://evil.test)\n````\n"
        lines, i = self.section(og.create_body(self.base(repro)))
        fence = lines[i]
        self.assertEqual(set(fence), {"`"})
        self.assertGreater(len(fence), 4)
        closes = [n for n in range(i, len(lines)) if lines[n] == fence]
        self.assertEqual(len(closes), 2)
        self.assertIn("[click](https://evil.test)", "\n".join(lines[closes[0]:closes[1]]))

    def test_a_repro_command_is_rendered_exactly(self):
        for cmd in ("npm install @scope/package@1.2.3", "pip install pkg==1.0"):
            lines, i = self.section(og.create_body(self.base(cmd)))
            self.assertEqual(lines[i:i + 3], ["```", cmd, "```"])

    def test_the_update_comment_never_carries_the_repro(self):
        # repro renders only in the create body, so the red-update path cannot regress it.
        body = og.comment_body(self.base("```\n@octocat REPRO-MARK"), "red")
        self.assertNotIn("REPRO-MARK", body)

    def test_plan_create_defuses_repro_and_plan_update_omits_it(self):
        inp = self.base("```\n@octocat REPRO-MARK")
        created = json.dumps(og.plan(inp, []))
        self.assertIn("REPRO-MARK", created)
        tracker = {"number": 9, "title": og.issue_title(inp["lane"]),
                   "user": {"login": "github-actions[bot]"}, "body": "open"}
        updated = json.dumps(og.plan(inp, [tracker]))
        self.assertNotIn("REPRO-MARK", updated)


class InlineSpanTests(unittest.TestCase):
    HOSTILE = "a` **bold** @octocat\n\n# head ``"

    def test_job_and_step_names_cannot_break_out_of_their_span(self):
        api = og.Api("o/r", "t")
        jobs = [{"name": self.HOSTILE, "conclusion": "failure", "id": 0,  # 0: no log fetch, never the network
                 "steps": [{"name": self.HOSTILE, "conclusion": "failure"}]}]
        detail = api._context_from_jobs(jobs)["detail"]
        self.assertNotIn("\n", detail)
        self.assertNotIn("@octocat", detail)
        inp = dict(load("first_red_opens_issue.json")["input"], detail=detail)
        for body in (og.comment_body(inp, "red"), og.create_body(inp)):
            self.assertNotIn("@octocat", body)
            self.assertIn("- First failure: job ```", body)  # delimiter longer than the value's run of two

    def test_manifest_fields_in_the_issue_text_are_spans_and_defused(self):
        inp = dict(load("first_red_opens_issue.json")["input"], lane="x`y @octocat", job="j``\n@octocat",
                   workflow="w`.yml", area="@octocat")
        for body in (og.create_body(inp), og.comment_body(inp, "red")):
            self.assertNotIn("@octocat", body)
        self.assertNotIn("\n@", og.create_body(inp))

    def test_a_plain_value_keeps_single_backticks(self):
        self.assertEqual(og._span("lane-1"), "`lane-1`")
        self.assertEqual(og._span("`x"), "`` `x ``")


class ExcerptRenderingTests(unittest.TestCase):
    HOSTILE = "ok\n```\n[click](https://evil.test) thanks @octocat\n~~~\n````\n##[error]boom"

    def fence_of(self, body):
        lines = body.splitlines()
        i = lines.index("<details><summary>Log excerpt</summary>")
        return lines[i + 2]

    def test_the_fence_is_longer_than_any_backtick_run_in_the_log(self):
        inp = dict(load("first_red_opens_issue.json")["input"], excerpt=self.HOSTILE)
        for kind, body in (("create", og.create_body(inp)), ("update", og.comment_body(inp, "red"))):
            fence = self.fence_of(body)
            self.assertEqual(set(fence), {"`"}, kind)
            self.assertGreater(len(fence), 4, kind)  # the log holds a four-backtick run
            lines = body.splitlines()
            opens = [i for i, l in enumerate(lines) if l == fence]
            self.assertEqual(len(opens), 2, kind)  # no line of the log closes it early
            self.assertIn("[click](https://evil.test)", "\n".join(lines[opens[0]:opens[1]]), kind)

    def test_mentions_in_a_log_are_neutralised(self):
        inp = dict(load("first_red_opens_issue.json")["input"], excerpt=self.HOSTILE)
        self.assertNotIn("@octocat", og.comment_body(inp, "red"))
        self.assertNotIn("@octocat", og.create_body(inp))

    def test_an_ordinary_excerpt_keeps_the_three_backtick_fence(self):
        inp = dict(load("first_red_opens_issue.json")["input"], excerpt="plain failure")
        self.assertEqual(self.fence_of(og.comment_body(inp, "red")), "```")


class HeartbeatNotesTests(unittest.TestCase):
    LANE = {"lane": "hb", "workflow": "hb.yml", "job": "offgate-report", "severity": "advisory",
            "platform": "any", "area": "ci", "max_hours": 48}

    def tracker(self, number, login="github-actions[bot]"):
        return {"number": number, "title": og.issue_title("hb"), "user": {"login": login}, "body": "open"}

    def test_markers_are_read_from_the_tracker_the_planner_writes_to(self):
        marker = og.MARKER.format(url="https://example.test/o/r/actions/workflows/hb.yml#last-run-none", conclusion="missing")

        class Api(LiveTrackerApi):
            def call(self, method, path, body=None, query=None):
                if method == "GET" and "/issues/" in path and path.endswith("/comments"):
                    # only the NEWER duplicate (#9) carries the marker
                    self.calls.append((method, path, body, query))
                    return [{"user": {"login": "github-actions[bot]"}, "body": "x\n" + marker}] if "/9/" in path else []
                return super().call(method, path, body, query)

        calls = run_live_heartbeat(self.LANE, Api([], issues=[self.tracker(9), self.tracker(4)]))
        self.assertTrue([c for c in calls if c[0] == "POST" and c[1] == "/issues/4/comments"])
        self.assertFalse([c for c in calls if c[1] == "/issues/9/comments" and c[0] == "POST"])

    def test_a_second_cadence_gap_on_an_open_tracker_is_reported_again(self):
        def gap_marker(created):
            return og.MARKER.format(url=f"https://example.test/o/r/actions/workflows/hb.yml#last-run-{created}", conclusion="missing")

        old = "2026-01-01T00:00:00Z"
        runs = [{"id": 31, "status": "completed", "conclusion": "success", "created_at": old,
                 "head_sha": "a" * 40, "html_url": "u"}]
        # The tracker recorded a gap after run 30; the lane then ran (31) and went stale again.
        comments = [{"user": {"login": "github-actions[bot]"}, "body": "gap\n" + gap_marker(30)}]
        calls = run_live_heartbeat(self.LANE, LiveTrackerApi(runs, comments=comments, issues=[self.tracker(5)]))
        self.assertTrue([c for c in calls if c[0] == "POST" and c[1] == "/issues/5/comments"])
        # Control: the same gap, already recorded after run 31, is not repeated.
        comments = [{"user": {"login": "github-actions[bot]"}, "body": "gap\n" + gap_marker(31)}]
        calls = run_live_heartbeat(self.LANE, LiveTrackerApi(runs, comments=comments, issues=[self.tracker(5)]))
        self.assertFalse([c for c in calls if c[0] == "POST"])

    def test_a_failed_jobs_read_keeps_the_workflow_result_unless_a_watched_job_decides_it(self):
        fresh = dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")  # clock-ok: cmd_heartbeat reads the real clock
        red = {"id": 8, "status": "completed", "conclusion": "failure", "created_at": fresh,
               "head_sha": "a" * 40, "html_url": "https://example.test/runs/8"}

        class Api(LiveTrackerApi):
            def call(self, method, path, body=None, query=None):
                if path.endswith("/jobs"):
                    self.calls.append((method, path, body, query))
                    raise OSError("jobs unavailable")
                return super().call(method, path, body, query)

        lane = dict(self.LANE, job=None)
        calls = run_live_heartbeat(lane, Api([red]))
        created = [c for c in calls if c[0] == "POST" and c[1] == "/issues"]
        self.assertEqual(len(created), 1)
        self.assertIn("https://example.test/runs/8", created[0][2]["body"])
        calls = run_live_heartbeat(dict(lane, watch_job="Windows"), Api([red]))
        self.assertEqual([c for c in calls if c[0] == "POST"], [])


class LastGreenCriteriaTests(unittest.TestCase):
    class Fake(og.Api):
        def __init__(self, runs, jobs):
            super().__init__("o/r", "t")
            self.runs, self.jobs, self.queries = runs, jobs, []

        def call(self, method, path, body=None, query=None):
            if path.endswith("/runs"):
                self.queries.append(query)
                return {"workflow_runs": self.runs}
            return {"jobs": self.jobs[int(path.split("/")[-2])]}

    def test_the_lane_event_is_part_of_the_history_query(self):
        api = self.Fake([{"id": 3, "head_sha": "s" * 40, "html_url": "u"}], {})
        self.assertEqual(api.last_green("w.yml", event="schedule")["last_green_sha"], "s" * 40)
        self.assertEqual(api.queries[0]["event"], "schedule")
        api.last_green("w.yml")
        self.assertNotIn("event", api.queries[1])

    def test_a_watched_job_is_judged_by_its_own_result_and_only_runs_before_the_failure(self):
        runs = [
            {"id": 40, "conclusion": "success", "head_sha": "4" * 40, "html_url": "u40"},   # at/after the failing run
            {"id": 30, "conclusion": "failure", "head_sha": "3" * 40, "html_url": "u30"},   # aggregate red, watched job red
            {"id": 20, "conclusion": "failure", "head_sha": "2" * 40, "html_url": "u20"},   # aggregate red, watched job green
            {"id": 10, "conclusion": "success", "head_sha": "1" * 40, "html_url": "u10"},
        ]
        jobs = {30: [{"name": "Windows build", "conclusion": "failure"}],
                20: [{"name": "Windows build", "conclusion": "success"}, {"name": "Linux", "conclusion": "failure"}],
                10: [{"name": "Windows build", "conclusion": "success"}]}
        api = self.Fake(runs, jobs)
        got = api.last_green("w.yml", event="schedule", watch_job="Windows", before_id=40)
        self.assertEqual(got["last_green_sha"], "2" * 40)
        self.assertEqual(api.queries[0]["status"], "completed")


class WorkflowWiringTests(unittest.TestCase):
    def test_reusable_workflow_is_least_privilege_and_non_blocking(self):
        text = (WORKFLOWS / "offgate-report.yml").read_text(encoding="utf-8")
        self.assertIn("on:\n  workflow_call:\n", text)
        self.assertNotIn("pull_request", text.split("jobs:")[0].split("\non:")[1])
        self.assertIn("\npermissions:\n  contents: read\n  issues: write\n  actions: read\n\njobs:", text)
        steps = text.split("    steps:\n", 1)[1]
        starts = steps.count("      - ")
        self.assertGreaterEqual(starts, 2)
        self.assertEqual(steps.count("        continue-on-error: true\n"), starts)
        self.assertNotIn("${{ github.event_name", text)
        self.assertNotIn("github.event_name ==", text)

    def test_only_reports_on_the_same_ref_share_a_concurrency_group(self):
        text = (WORKFLOWS / "offgate-report.yml").read_text(encoding="utf-8")
        self.assertIn("      group: offgate-report-${{ inputs.lane }}-${{ github.ref }}\n", text)
        self.assertIn("      cancel-in-progress: false\n", text)

    def test_every_caller_runs_always_with_exact_permissions(self):
        callers = 0
        for path in sorted(WORKFLOWS.glob("*.yml")):
            text = path.read_text(encoding="utf-8")
            if not re.search(r"(?m)^    uses: \./\.github/workflows/offgate-report\.yml$", text):
                continue
            callers += 1
            job = job_block(path.name, "offgate-report")
            self.assertIn("    if: always()\n", job, path.name)
            self.assertIn("    permissions:\n      contents: read\n      issues: write\n      actions: read\n", job, path.name)
            self.assertRegex(job, r"    needs: \[[^\]]+\]\n", path.name)
        manifest = json.loads(og.MANIFEST.read_text(encoding="utf-8"))
        self.assertEqual(callers, len({lane["workflow"] for lane in manifest["lanes"] if lane["job"] is not None}))

    def test_heartbeat_is_not_a_pull_request_check(self):
        text = (WORKFLOWS / "offgate-heartbeat.yml").read_text(encoding="utf-8")
        head = text.split("permissions:")[0]
        self.assertIn("schedule:", head)
        self.assertNotIn("pull_request", head)
        self.assertNotIn("push:", head)


if __name__ == "__main__":
    unittest.main()
