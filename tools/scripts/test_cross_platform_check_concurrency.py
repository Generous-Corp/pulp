#!/usr/bin/env python3
"""Pin cross-platform-check.yml's concurrency and tracking-issue scope.

Dispatches from different branches must run in parallel (one group per ref),
two runs of one ref must still queue rather than cancel, only main's runs may
open or close the per-platform tracking issues, and the issue's bisect anchor
(the last green run) must come from main, never from a proof branch.
The tracking job's scripts also run here, against a fake gh.

Run:  python3 tools/scripts/test_cross_platform_check_concurrency.py
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import tempfile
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
        self.assertIn("Cross-platform check [(]", script)

    def test_a_skipped_leg_leaves_its_tracking_issue_alone(self) -> None:
        steps = load()["jobs"]["tracking-issues"]["steps"]
        script = next(s["run"] for s in steps if s.get("name") == "Maintain tracking issues")
        skipped = script.index('if [ "$result" = "skipped" ]; then')
        self.assertLess(skipped, script.index("gh issue close"))
        self.assertLess(skipped, script.index("gh issue create"))

    def test_a_partial_dispatch_has_a_title_of_its_own(self) -> None:
        self.assertIn(
            "(inputs.windows_only || inputs.windows_runner_selector_json) "
            "&& 'Cross-platform check (partial dispatch)'", load()["run-name"])


FAKE_GH = """#!/bin/bash
printf '%s\\n' "$*" >> "$GH_LOG"
case "$1 $2" in
  "api --paginate")
    while [ "$1" != "--jq" ]; do shift; done
    for page in "$GH_PAGES"/*.json; do jq -r "$2" "$page"; done ;;
  "api "*)
    while [ "$1" != "--jq" ]; do shift; done
    set -- "$GH_PAGES"/*.json "$2"
    jq -r "${!#}" "$1" ;;
  "issue list") echo '{}' ;;
esac
"""


@unittest.skipUnless(shutil.which("jq") and shutil.which("bash"), "needs bash and jq")
class TrackingScriptTests(unittest.TestCase):
    """The tracking job's own scripts, with a gh that answers from files."""

    def run_step(self, name: str, env: dict[str, str], pages: list[list[dict]] | None = None):
        steps = load()["jobs"]["tracking-issues"]["steps"]
        script = next(s["run"] for s in steps if s["name"] == name)
        for expression, value in (("github.repository", "o/r"), ("github.run_id", "1"),
                                  ("github.server_url", "https://github.example")):
            script = script.replace("${{ " + expression + " }}", value)
        self.assertIsNone(re.search(r"\$\{\{", script))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "bin").mkdir()
            (root / "pages").mkdir()
            gh = root / "bin" / "gh"
            gh.write_text(FAKE_GH, encoding="utf-8")
            gh.chmod(0o755)
            for index, runs in enumerate(pages or []):
                (root / "pages" / f"{index}.json").write_text(
                    json.dumps({"workflow_runs": runs}), encoding="utf-8")
            (root / "log").touch()
            (root / "output").touch()
            done = subprocess.run(
                ["bash", "-c", script], cwd=root, capture_output=True, text=True, encoding="utf-8",
                check=False, env={
                    **os.environ, "PATH": f"{root / 'bin'}{os.pathsep}{os.environ['PATH']}",
                    "GH_LOG": str(root / "log"), "GH_PAGES": str(root / "pages"),
                    "GITHUB_OUTPUT": str(root / "output"), "RUN_SHA": "tip", "RUN_URL": "url", **env})
            self.assertEqual(done.returncode, 0, done.stderr)
            body = root / "body-windows.md"
            return ((root / "output").read_text(encoding="utf-8"),
                    (root / "log").read_text(encoding="utf-8").splitlines(),
                    body.read_text(encoding="utf-8") if body.exists() else "")

    def tracker(self, windows: str, runner: str) -> tuple[list[str], str]:
        _, calls, body = self.run_step("Maintain tracking issues", {
            "LINUX_RESULT": "success", "LINUX_ARM64_RESULT": "skipped", "ANDROID_RESULT": "success",
            "WINDOWS_RESULT": windows, "WINDOWS_RUNNER_RESULT": runner,
            "LAST_GREEN_SHA": "", "COMMIT_RANGE": "", "COMPARE_URL": ""})
        return [call for call in calls if call.startswith("issue create")], body

    def test_a_failed_runner_lookup_opens_the_windows_tracker(self) -> None:
        for result in ("failure", "cancelled"):
            with self.subTest(result=result):
                created, body = self.tracker("skipped", result)
                self.assertEqual(len(created), 1, created)
                self.assertIn("Cross-platform Windows check is broken", created[0])
                self.assertIn(f"Windows runner lookup: `{result}`", body)

    def test_a_planned_skip_opens_nothing(self) -> None:
        self.assertEqual(self.tracker("skipped", "skipped"), ([], ""))
        # Control: a failed Windows job opens the tracker through the same path.
        self.assertEqual(len(self.tracker("failure", "success")[0]), 1)

    def last_green(self, pages: list[list[dict]]) -> str:
        output, _, _ = self.run_step("Resolve commit range since last green run", {}, pages)
        return dict(line.split("=", 1) for line in output.splitlines())["last_green_sha"]

    def test_a_full_green_run_is_found_behind_many_partial_ones(self) -> None:
        def run(number: int, title: str) -> dict:
            return {"id": number, "display_title": title, "head_sha": f"sha{number}"}

        partial = [
            "Cross-platform check (without Linux ARM64)", "Cross-platform check (partial dispatch)",
            "X11 diagnosis (diagnostic, not a nightly)",
        ]
        page = [run(100 + n, partial[n % 3]) for n in range(100)]
        full = [run(1, "Cross-platform check"), run(20, "Cross-platform check"), run(10, "Cross-platform check")]
        # Run 1 is the current one, so the next full run is the anchor.
        self.assertEqual(self.last_green([page, page, full]), "sha20")
        self.assertEqual(self.last_green([page]), "")


if __name__ == "__main__":
    unittest.main()
