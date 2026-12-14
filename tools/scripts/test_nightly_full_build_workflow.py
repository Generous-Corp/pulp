#!/usr/bin/env python3
"""Structure tests for the nightly full build and the stale-run reaper.

The nightly is the only run of the test labels the per-PR gate excludes. It
was cancelled in 20 of 30 runs because its serial ctest outgrew the reaper's
240-minute cutoff. These tests hold the properties that keep that from
recurring: the ctest runs in parallel at the governed share with a per-test
timeout, the job budget stays under the reaper's cutoff, and the freshness
alarm exists and reads the nightly.
"""
from __future__ import annotations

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
        # Setup (checkout, deps, configure) took under 10 minutes; allow 20.
        budget = self.steps["build"]["timeout-minutes"] + self.steps["test"]["timeout-minutes"] + 20
        self.assertLessEqual(budget, self.job["timeout-minutes"])

    def test_ctest_is_parallel_governed_and_bounded_per_test(self):
        run = self.steps["test"]["run"]
        self.assertRegex(run, r"ctest --test-dir[^\n]*-j\"?\$\{jobs\}\"?")
        self.assertIn("--timeout 120", run)
        self.assertIn("governed-build.sh --probe-jobs", run)
        # No whole-machine core count.
        self.assertNotRegex(run, r"hw\.ncpu|nproc|_NPROCESSORS_ONLN")
        # The one run of the excluded label groups: nothing is excluded.
        self.assertNotRegex(run, r"-LE|--label-exclude")

    def test_unfinished_ctest_is_reported_not_passed(self):
        compute = self.steps["report"]["run"]
        self.assertIn("nightly_ctest_report.py decide", compute)
        self.assertEqual(self.steps["report"]["if"], "always()")
        self.assertIn("steps.test.outputs.status", self.steps["report"]["env"]["TEST_STATUS"])

    def test_tracking_issue_carries_the_ctest_summary(self):
        self.assertIn("ctest-summary.md", self.steps["Maintain tracking issue"]["run"])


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
