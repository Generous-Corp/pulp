#!/usr/bin/env python3
"""Pin cross-platform-check.yml's concurrency and tracking-issue scope.

Dispatches from different branches must run in parallel (one group per ref),
two runs of one ref must still queue rather than cancel, only main's runs may
open or close the per-platform tracking issues, and the issue's bisect anchor
(the last green run) must come from main, never from a proof branch.

Run:  python3 tools/scripts/test_cross_platform_check_concurrency.py
"""

from __future__ import annotations

import unittest
from pathlib import Path

import yaml

WORKFLOW = (
    Path(__file__).resolve().parent.parent.parent
    / ".github" / "workflows" / "cross-platform-check.yml"
)


def load() -> dict:
    return yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))


class CrossPlatformCheckConcurrencyTests(unittest.TestCase):
    def test_concurrency_is_per_ref_and_queues(self) -> None:
        concurrency = load()["concurrency"]
        self.assertIn("${{ github.ref }}", concurrency["group"])
        self.assertIs(concurrency["cancel-in-progress"], False)

    def test_a_windows_proof_dispatch_never_shares_the_nightly_group(self) -> None:
        group = load()["concurrency"]["group"]
        # The nightly (no inputs) keys on the ref alone; a dispatch that sets
        # either Windows input gets a per-run suffix.
        self.assertTrue(group.startswith("cross-platform-check-${{ github.ref }}"))
        self.assertIn("inputs.windows_only || inputs.windows_runner_selector_json", group)
        self.assertIn("format('-dispatch-{0}', github.run_id)", group)
        self.assertIn("|| ''", group)

    def test_only_main_maintains_tracking_issues(self) -> None:
        condition = load()["jobs"]["tracking-issues"]["if"]
        self.assertIn("always()", condition)
        self.assertIn("github.ref == 'refs/heads/main'", condition)

    def test_last_green_anchor_is_read_from_main_only(self) -> None:
        steps = load()["jobs"]["tracking-issues"]["steps"]
        script = next(s["run"] for s in steps if s.get("id") == "range")
        self.assertIn("runs?status=success&branch=main", script)

    def test_only_linux_arm64_skips_on_the_other_days_cron(self) -> None:
        document = load()
        # PyYAML reads the bare `on:` key as True.
        triggers = document.get("on", document.get(True))
        crons = [entry["cron"] for entry in triggers["schedule"]]
        self.assertEqual(crons, ["17 7 * * 1", "17 7 * * 0,2-6"])
        others = crons[1]
        skip = f"github.event.schedule != '{others}'"
        jobs = document["jobs"]
        self.assertIn(skip, jobs["linux-arm64"]["if"])
        for name in ("linux", "android", "windows-runner", "windows"):
            self.assertNotIn("github.event.schedule", jobs[name]["if"], name)
        # A run that skipped legs must not become the last-green anchor.
        self.assertIn(f"github.event.schedule == '{others}'", document["run-name"])
        script = next(
            s["run"] for s in jobs["tracking-issues"]["steps"] if s.get("id") == "range"
        )
        self.assertIn("Cross-platform check [(]without", script)

    def test_a_skipped_leg_leaves_its_tracking_issue_alone(self) -> None:
        steps = load()["jobs"]["tracking-issues"]["steps"]
        script = next(s["run"] for s in steps if s.get("name") == "Maintain tracking issues")
        skipped = script.index('if [ "$result" = "skipped" ]; then')
        self.assertLess(skipped, script.index("gh issue close"))
        self.assertLess(skipped, script.index("gh issue create"))


if __name__ == "__main__":
    unittest.main()
