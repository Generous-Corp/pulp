#!/usr/bin/env python3
"""Structure tests for the nightly full build and the stale-run reaper.

The nightly is the only run of the test labels the per-PR gate excludes. It
was cancelled in 20 of 30 runs because its serial ctest outgrew the reaper's
240-minute cutoff, and a single 3-core runner still could not finish it at
-j3. These tests hold the properties that keep that from recurring: the suite
is split into ctest shards on separate runners that together run every test,
each shard runs in parallel at the governed share with a per-test timeout and
a budget under the reaper's cutoff, one report job combines the shards, and
the freshness alarm exists and reads the nightly.
"""
from __future__ import annotations

import datetime
import json
import pathlib
import re
import unittest

import yaml

ROOT = pathlib.Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github" / "workflows"


def load(name: str) -> dict:
    return yaml.safe_load((WORKFLOWS / name).read_text(encoding="utf-8"))


def steps(workflow: dict, job: str) -> dict:
    return {step.get("id") or step.get("name") or step.get("uses"): step for step in workflow["jobs"][job]["steps"]}


class NightlyBudgetTests(unittest.TestCase):
    def setUp(self):
        self.nightly = load("nightly-full-build.yml")
        self.job = self.nightly["jobs"]["full-build"]
        self.steps = steps(self.nightly, "full-build")

    def test_job_budget_is_below_the_reaper_cutoff(self):
        reaper = (WORKFLOWS / "stale-run-reaper.yml").read_text(encoding="utf-8")
        cutoff = int(re.search(r"github\.event\.inputs\.in_progress_max_minutes \|\| '(\d+)'", reaper).group(1))
        self.assertLess(self.job["timeout-minutes"], cutoff)
        # Setup (checkout, deps, configure) took about 7 minutes; allow 13.
        # Five more cover recording the result and uploading the diagnostics.
        budget = self.steps["build"]["timeout-minutes"] + self.steps["test"]["timeout-minutes"] + 13 + 5
        self.assertLessEqual(budget, self.job["timeout-minutes"])
        # The reaper counts from the run's start, and the report job starts
        # after the slowest shard: a shard that runs out its budget must still
        # leave the report job, plus 10 minutes of queueing, under the cutoff,
        # or the run is reaped before the tracking issue is written.
        # Every job that can run after the shards counts, not just the report:
        # the tracker job runs after it, so the whole `needs` chain is summed.
        chain = self.longest_needs_chain()
        self.assertEqual(chain, ["full-build", "report", "tracker"])
        total = sum(self.nightly["jobs"][name]["timeout-minutes"] for name in chain)
        self.assertLessEqual(total + 10, cutoff, f"chain {chain} totals {total} min")
        # A calling tier budgets 229 minutes for the longest needs chain.
        self.assertLessEqual(total, 229, f"chain {chain} totals {total} min")

    def longest_needs_chain(self):
        jobs = self.nightly["jobs"]

        def need_list(name):
            needs = jobs[name].get("needs") or []
            return [needs] if isinstance(needs, str) else list(needs)

        def best(name):
            tails = [best(parent) for parent in need_list(name)]
            return max(tails, key=lambda chain: sum(jobs[j]["timeout-minutes"] for j in chain), default=[]) + [name]

        return max((best(name) for name in jobs),
                   key=lambda chain: sum(jobs[j]["timeout-minutes"] for j in chain))

    def test_each_shard_uploads_its_ctest_junit(self):
        run = self.steps["test"]["run"]
        self.assertIn('--output-junit "${GITHUB_WORKSPACE}/ctest-junit-shard-${CTEST_SHARD}.xml"', run)
        upload = self.steps["Upload ctest JUnit"]
        self.assertEqual(upload["if"], "always()")
        self.assertEqual(upload["with"]["name"], "nightly-ctest-junit-shard-${{ matrix.shard }}")
        self.assertEqual(upload["with"]["path"], "ctest-junit-shard-${{ matrix.shard }}.xml")

    def test_ctest_is_parallel_governed_and_bounded_per_test(self):
        run = self.steps["test"]["run"]
        self.assertRegex(run, r"ctest --test-dir[^\n]*-j\"?\$\{jobs\}\"?")
        self.assertIn("--timeout 120", run)
        self.assertIn("governed-build.sh --probe-jobs", run)
        # No whole-machine core count.
        self.assertNotRegex(run, r"hw\.ncpu|nproc|_NPROCESSORS_ONLN")
        # The one run of the excluded label groups: nothing is excluded.
        self.assertNotRegex(run, r"-LE|--label-exclude")

    def test_suite_is_split_into_shards_that_cover_every_test(self):
        shards = int(self.job["env"]["CTEST_SHARDS"])
        self.assertGreaterEqual(shards, 2)
        # Shard k of N runs tests k, k+N, k+2N, ...; shards 1..N cover the suite once.
        self.assertEqual(self.job["strategy"]["matrix"]["shard"], list(range(1, shards + 1)))
        self.assertEqual(self.job["env"]["CTEST_SHARD"], "${{ matrix.shard }}")
        self.assertIs(self.job["strategy"]["fail-fast"], False)
        self.assertRegex(self.steps["test"]["run"], r'-I "\$\{CTEST_SHARD\},,\$\{CTEST_SHARDS\}"')
        self.assertEqual(int(self.nightly["jobs"]["report"]["env"]["CTEST_SHARDS"]), shards)

    def test_ctest_status_comes_from_the_log_not_the_exit_code_alone(self):
        run = self.steps["test"]["run"]
        self.assertIn('pipe_rc=("${PIPESTATUS[@]}")', run)
        self.assertIn("ctest_rc=${pipe_rc[0]}", run)
        # Both pipeline members are read: a failed tee means a log that may be cut short.
        self.assertIn("tee_rc=${pipe_rc[1]}", run)
        self.assertRegex(run, r'if \[ "\$\{tee_rc\}" -ne 0 \]; then[\s\S]*?ctest_status=incomplete')
        self.assertIn('nightly_ctest_report.py classify ctest-nightly.log --exit-code "${ctest_rc}"', run)
        self.assertIn('echo "status=${ctest_status}"', run)
        self.assertNotRegex(run, r"if ctest ")

    def run_status_block(self, ctest_log, ctest_rc, tee_ok=True, listed="b"):
        """Run the real status block of the test step with a stub ctest and tee."""
        import subprocess, tempfile
        run = self.steps["test"]["run"]
        block = run[run.index("set +e"):run.index('echo "status=${ctest_status}"') + len('echo "status=${ctest_status}"')]
        # Keep only the ctest pipeline and the status logic: drop the long comment-only parts.
        with tempfile.TemporaryDirectory() as tmp:
            out = pathlib.Path(tmp) / "out"  # GITHUB_OUTPUT target; the block's echo is read from stdout
            tee = "tee() { cat > /dev/null; return 3; }" if not tee_ok else 'tee() { command tee "$@"; }'
            (pathlib.Path(tmp) / "ctest-junit-shard-1.xml").write_text(
                '<testsuite><testcase name="b" status="fail"/></testsuite>', encoding="utf-8")
            known = pathlib.Path(tmp) / "known.json"
            today = datetime.datetime.now(datetime.timezone.utc).date().isoformat()
            known.write_text(json.dumps({"entries": [{
                "test": listed, "added": today, "until": today,
                "issue": "https://github.com/Generous-Corp/pulp/issues/1"}]}), encoding="utf-8")
            block = block.replace("--list tools/ci/nightly_known_failures.json", f"--list {known}")
            script = "\n".join([
                "set -eo pipefail", f"ln -s {ROOT}/tools tools",
                "ctest() { printf '%s' \"$FAKE_LOG\"; return \"$FAKE_RC\"; }", tee,
                f'GITHUB_OUTPUT="{out}"', f'GITHUB_WORKSPACE="{tmp}"',
                "CTEST_SHARD=1 CTEST_SHARDS=2 BUILD_DIR=b", "jobs=2", block])
            env = {"PATH": "/usr/bin:/bin:/opt/homebrew/bin", "ROOT": str(ROOT), "FAKE_LOG": ctest_log,
                   "FAKE_RC": str(ctest_rc), "HOME": tmp}
            proc = subprocess.run(["bash", "-c", script], env=env, capture_output=True, text=True, encoding="utf-8", cwd=tmp)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return proc.stdout.strip().splitlines()[-1]

    GOOD = (
        "1/2 Test   #1: a ...   Passed    0.1 sec\n2/2 Test   #2: b ...***Failed    0.2 sec\n\n"
        "50% tests passed, 1 tests failed out of 2\n")

    def test_status_block_reports_a_complete_failing_run_as_fail(self):
        self.assertEqual(self.run_status_block(self.GOOD, 8), "status=fail")

    def test_status_block_reports_an_unlisted_failing_test(self):
        self.assertEqual(self.run_status_block(self.GOOD, 8, listed="a"), "status=unlisted")

    def test_status_block_reports_incomplete_when_tee_fails_even_with_a_perfect_log(self):
        self.assertEqual(self.run_status_block(self.GOOD, 8, tee_ok=False), "status=incomplete")

    def test_status_block_reports_incomplete_for_an_empty_selection_and_startup_error(self):
        self.assertEqual(self.run_status_block("No tests were found!!!\n", 0), "status=incomplete")
        self.assertEqual(self.run_status_block("Errors while running CTest\n", 8), "status=incomplete")

    def test_a_failed_build_or_incomplete_ctest_fails_the_shard_after_the_uploads(self):
        names = list(self.steps)
        final = self.steps["Fail the shard on a broken build or an incomplete ctest"]
        self.assertEqual(names[-1], "Fail the shard on a broken build or an incomplete ctest")
        self.assertLess(names.index("Upload ctest JUnit"), len(names) - 1)
        self.assertEqual(final["if"], "always()")
        run = final["run"]
        self.assertIn('"${BUILD_STATUS}" = "pass"', run)
        # Only listed failing tests leave a completed run passing.
        self.assertRegex(run, r"pass\|fail\) ;;")
        self.assertRegex(run, r"unlisted\) .*exit 1")
        self.assertIn("exit 1", run)

    def test_each_shard_records_its_statuses_for_the_report(self):
        record = self.steps["Record shard result"]
        self.assertEqual(record["if"], "always()")
        self.assertIn("steps.build.outputs.status", record["env"]["BUILD_STATUS"])
        self.assertIn("steps.test.outputs.status", record["env"]["TEST_STATUS"])
        self.assertIn("shard-status.txt", record["run"])
        upload = self.steps["Upload build + test logs"]
        self.assertEqual(upload["if"], "always()")
        self.assertIn("matrix.shard", upload["with"]["name"])
        self.assertIn("shard-status.txt", upload["with"]["path"])


class KnownFailureGateScopeTests(unittest.TestCase):
    def test_the_gate_cannot_run_on_a_pull_request(self):
        nightly = load("nightly-full-build.yml")
        triggers = nightly.get("on", nightly.get(True))
        self.assertEqual(set(triggers), {"schedule", "workflow_dispatch", "workflow_call"})

    def test_a_caller_that_is_not_the_nightly_keeps_its_verdict(self):
        step = load("nightly-full-build.yml")["jobs"]["full-build"]["steps"]
        test = next(s for s in step if s.get("id") == "test")
        self.assertIn("inputs.report_issue", test["env"]["KNOWN_GATE"])
        self.assertIn('[ "${KNOWN_GATE:-true}" != false ]', test["run"])


    def test_a_callers_schedule_does_not_advance_the_pass_streaks(self):
        steps = load("nightly-full-build.yml")["jobs"]["report"]["steps"]
        save = next(s for s in steps if s.get("name") == "Save the pass streaks")
        self.assertIn("format('{0}', inputs.report_issue) != 'false'", save["if"])
        self.assertIn("github.event_name == 'schedule'", save["if"])


class NightlyCallableTests(unittest.TestCase):
    """Other CI tiers call the nightly as a reusable workflow."""

    def setUp(self):
        self.nightly = load("nightly-full-build.yml")
        # PyYAML reads the bare `on` key as True.
        self.on = self.nightly.get(True, self.nightly.get("on"))

    def test_workflow_is_callable_with_report_issue_defaulting_on(self):
        call = self.on["workflow_call"]
        report_issue = call["inputs"]["report_issue"]
        self.assertEqual(report_issue["type"], "boolean")
        self.assertIs(report_issue["default"], True)
        self.assertIn("schedule", self.on)
        self.assertIn("workflow_dispatch", self.on)

    def test_call_result_is_the_aggregate_verdict(self):
        # A called workflow whose jobs all skipped reports success, so the
        # caller reads the report job's computed result instead.
        self.assertEqual(self.on["workflow_call"]["outputs"]["result"]["value"], "${{ jobs.report.outputs.result }}")
        self.assertEqual(self.nightly["jobs"]["report"]["outputs"]["result"], "${{ steps.report.outputs.result }}")

    def test_tracking_issue_is_gated_on_report_issue(self):
        step = self.nightly["jobs"]["tracker"]
        # Schedule and dispatch runs have a null input. Actions expressions
        # coerce null and false both to 0, so `inputs.report_issue != false`
        # (or `== null`) is false there and would silence the nightly's own
        # tracker. Only a string comparison tells null from false.
        self.assertIn("format('{0}', inputs.report_issue) != 'false'", " ".join(step["if"].split()))

    def test_concurrency_group_is_not_inherited_by_a_caller(self):
        group = self.nightly["concurrency"]["group"]
        self.assertIn("${{ github.workflow }}", group)
        self.assertIs(self.nightly["concurrency"]["cancel-in-progress"], False)


class NightlyTrackerTests(unittest.TestCase):
    def setUp(self):
        self.nightly = load("nightly-full-build.yml")
        self.job = self.nightly["jobs"]["tracker"]

    def test_only_primary_main_runs_write_the_tracker_and_writes_are_serialized(self):
        condition = " ".join(self.job["if"].split())
        self.assertIn("github.ref == 'refs/heads/main'", condition)
        self.assertIn("github.repository == vars.PULP_PRIMARY_REPO", condition)
        self.assertIn("format('{0}', inputs.report_issue) != 'false'", condition)
        self.assertEqual(self.job["needs"], "report")
        self.assertIs(self.job["concurrency"]["cancel-in-progress"], False)
        self.assertIn("github.repository", self.job["concurrency"]["group"])

    def test_the_report_job_does_not_write_the_tracker(self):
        self.assertNotIn("Maintain tracking issue", steps(self.nightly, "report"))
        self.assertIn("Maintain tracking issue", steps(self.nightly, "tracker"))
        self.assertEqual(self.nightly["jobs"]["report"]["outputs"]["reason"], "${{ steps.report.outputs.reason }}")


class NightlyReportTests(unittest.TestCase):
    def setUp(self):
        self.nightly = load("nightly-full-build.yml")
        self.job = self.nightly["jobs"]["report"]
        self.steps = steps(self.nightly, "report")

    def test_report_runs_after_every_shard_whatever_happened(self):
        self.assertEqual(self.job["needs"], "full-build")
        self.assertTrue(self.job["if"].startswith("always()"))
        for step in self.steps.values():
            if "uses" in step and step["uses"].startswith("actions/checkout"):
                continue
            self.assertTrue(step.get("if", "").startswith("always()"), step.get("name"))

    def test_unfinished_ctest_in_any_shard_is_reported_not_passed(self):
        compute = self.steps["report"]["run"]
        self.assertIn("nightly_ctest_report.py decide", compute)
        # Every shard is read, and a missing record still passes an empty status.
        self.assertIn('seq 1 "${CTEST_SHARDS}"', compute)
        self.assertIn('--build "${build}" --test "${test}"', compute)

    def test_only_the_report_job_owns_the_tracking_issue(self):
        tracker = steps(self.nightly, "tracker")["Maintain tracking issue"]
        self.assertIn("ctest-summary.md", tracker["run"])
        self.assertIn("needs.report.outputs.test", tracker["env"]["TEST_STATUS"])
        shard_steps = steps(self.nightly, "full-build")
        self.assertNotIn("Maintain tracking issue", shard_steps)
        self.assertNotIn("Fail the run on broken build or tests", shard_steps)


class FreshnessAlarmTests(unittest.TestCase):
    def test_alarm_reads_the_nightly_on_main_with_a_36_hour_default(self):
        alarm = load("nightly-freshness-check.yml")
        job = alarm["jobs"]["check"]
        scan = steps(alarm, "check")["scan"]["run"]
        self.assertIn("nightly-full-build.yml/runs?branch=main", scan)
        self.assertEqual(job["env"]["MAX_AGE_HOURS"], "${{ github.event.inputs.max_age_hours || '36' }}")
        self.assertIn("schedule", alarm.get(True, alarm.get("on", {})))


if __name__ == "__main__":
    unittest.main()
