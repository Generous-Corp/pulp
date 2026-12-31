#!/usr/bin/env python3
"""Structural tests for the ruleset drift workflow.

These tests keep the checked-in branch protection intent aligned with the
workflow that compares it to GitHub's live ruleset. They are intentionally
offline: no GitHub API calls, no workflow dispatch, and no runner access.

Run:
    python3 tools/scripts/test_ruleset_drift_config.py
"""

from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

import yaml


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
WORKFLOW = REPO_ROOT / ".github" / "workflows" / "ruleset-drift-check.yml"
RULESET = REPO_ROOT / ".github" / "rulesets" / "main-protection.json"

# Mirrors LIVE enforcement, read from branches/main/protection — not from
# /rulesets, which reports no required_status_checks rule at all on this repo.
EXPECTED_REQUIRED_CONTEXTS = {
    "macos",
    "Enforce version & skill sync",
    "Build + prove + (owner-gated) deploy",
    "Vellum freeze",
    "Vellum trusted freeze",
    "drift-fast",
    "workflow-lint",
    "review-verdict",
}

EXPECTED_ADVISORY_CONTEXTS = {
    "AddressSanitizer (macOS ARM64)",
    "ThreadSanitizer (macOS ARM64)",
    "UndefinedBehaviorSanitizer (macOS ARM64)",
    "RealtimeSanitizer (Linux x86_64, Clang 18)",
}


def workflow_on(doc: dict) -> dict:
    """Return the GitHub Actions `on:` block from a PyYAML-loaded document."""
    # PyYAML's YAML 1.1 resolver treats the bare word "on" as boolean True.
    # GitHub Actions treats it as a literal key.
    return doc.get("on") or doc.get(True) or {}


def required_contexts(ruleset: dict) -> set[str]:
    contexts: set[str] = set()
    for rule in ruleset.get("rules", []):
        if rule.get("type") != "required_status_checks":
            continue
        params = rule.get("parameters", {})
        for check in params.get("required_status_checks", []):
            context = check.get("context")
            if context:
                contexts.add(context)
    return contexts


def advisory_contexts(ruleset: dict) -> set[str]:
    advisory = ruleset.get("advisory_status_checks", {})
    return {
        check["context"]
        for check in advisory.get("checks", [])
        if check.get("context")
    }


class RulesetDriftConfig(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow_text = WORKFLOW.read_text(encoding="utf-8")
        cls.workflow = yaml.safe_load(cls.workflow_text)
        cls.ruleset = json.loads(RULESET.read_text(encoding="utf-8"))

    def test_pull_request_trigger_is_scoped_to_ruleset_files(self) -> None:
        trigger = workflow_on(self.workflow)
        pull_request = trigger.get("pull_request", {})

        self.assertEqual(pull_request.get("branches"), ["main"])
        self.assertEqual(
            set(pull_request.get("paths", [])),
            {
                ".github/rulesets/**",
                ".github/workflows/ruleset-drift-check.yml",
            },
        )

    def test_manual_trigger_can_override_drift_failure(self) -> None:
        trigger = workflow_on(self.workflow)
        dispatch = trigger.get("workflow_dispatch", {})
        fail_on_drift = dispatch.get("inputs", {}).get("fail_on_drift", {})

        self.assertEqual(
            fail_on_drift.get("default"),
            "",
            "manual runs should default to the workflow's event-sensitive "
            "failure policy instead of forcing failures on every dispatch",
        )
        self.assertFalse(fail_on_drift.get("required", True))

    def test_workflow_points_at_checked_in_ruleset_name(self) -> None:
        diff_job = self.workflow["jobs"]["diff"]
        env = diff_job["env"]

        self.assertEqual(
            env["CHECKED_IN_PATH"],
            ".github/rulesets/main-protection.json",
        )
        self.assertEqual(env["RULESET_NAME"], self.ruleset["name"])
        self.assertEqual(self.ruleset["target"], "branch")
        self.assertEqual(self.ruleset["source_type"], "Repository")
        self.assertEqual(self.ruleset["enforcement"], "active")

    def test_required_and_advisory_contexts_stay_separate(self) -> None:
        required = required_contexts(self.ruleset)
        advisory = advisory_contexts(self.ruleset)

        self.assertEqual(required, EXPECTED_REQUIRED_CONTEXTS)
        self.assertEqual(advisory, EXPECTED_ADVISORY_CONTEXTS)
        self.assertTrue(
            required.isdisjoint(advisory),
            "slow sanitizer contexts must remain advisory-only unless branch "
            "protection policy changes explicitly",
        )

    def test_fetch_filters_out_inherited_org_rulesets(self) -> None:
        self.assertIn(
            "includes_parents=false",
            self.workflow_text,
            "ruleset drift fetch must ignore inherited org rulesets so a "
            "same-named org ruleset cannot mask repo-local drift",
        )
        self.assertIn(
            "source_type')=='Repository'",
            self.workflow_text,
            "ruleset id selection must require Repository source_type",
        )

    def test_pr_comment_is_fork_safe_and_scheduled_drift_fails(self) -> None:
        self.assertIn(
            "github.event.pull_request.head.repo.full_name == github.repository",
            self.workflow_text,
            "PR drift comments must be skipped for fork heads because their "
            "GITHUB_TOKEN cannot write issue comments",
        )
        self.assertIn(
            "steps.diff.outputs.drift == 'true' && github.event_name != 'pull_request'",
            self.workflow_text,
            "scheduled/manual drift must surface as a failing check while PR "
            "drift remains advisory",
        )


FAKE_GH = """#!/bin/bash
for path in "$@"; do :; done
case "$path" in
  */rulesets*) echo '[]' ;;
  */protection) echo 'gh: Resource not accessible by integration (HTTP 403)' >&2; exit 1 ;;
  */branches/main)
    [ -e "$FAKE_BRANCH" ] || { echo 'gh: Server Error (HTTP 502)' >&2; exit 1; }
    cat "$FAKE_BRANCH" ;;
  *) echo "unexpected: $path" >&2; exit 1 ;;
esac
"""


@unittest.skipUnless(shutil.which("bash"), "needs bash")
class LiveReadTests(unittest.TestCase):
    """The workflow's own scripts, with a gh that may not read branch protection."""

    def report(self, branch: object) -> tuple[bool, str]:
        steps = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))["jobs"]["diff"]["steps"]
        scripts = [next(s["run"] for s in steps if s.get("id") == name) for name in ("fetch", "diff")]
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root / "bin").mkdir()
            gh = root / "bin" / "gh"
            gh.write_text(FAKE_GH, encoding="utf-8")
            gh.chmod(0o755)
            if branch is not None:
                (root / "branch.json").write_text(json.dumps(branch), encoding="utf-8")
            env = {**os.environ, "PATH": f"{root / 'bin'}{os.pathsep}{os.environ['PATH']}",
                   "FAKE_BRANCH": str(root / "branch.json"), "GITHUB_OUTPUT": str(root / "output"),
                   "CHECKED_IN_PATH": str(RULESET), "RULESET_NAME": "main-protection",
                   "PROTECTED_BRANCH": "main"}
            for script in scripts:
                script = script.replace("${{ github.repository }}", "o/r")
                self.assertIsNone(re.search(r"\$\{\{", script))
                done = subprocess.run(["bash", "-c", script], cwd=root, env=env, check=False,
                                      capture_output=True, text=True, encoding="utf-8")
                self.assertEqual(done.returncode, 0, done.stderr)
            output = (root / "output").read_text(encoding="utf-8")
            self.assertRegex(output, r"(?m)^drift=(true|false)$")
            return "drift=true" in output, (root / "drift-report.md").read_text(encoding="utf-8")

    @staticmethod
    def branch(contexts: list[str]) -> dict:
        checks = {"contexts": contexts, "checks": [{"context": c, "app_id": 1} for c in contexts]}
        return {"protected": True, "protection": {"enabled": True, "required_status_checks": checks}}

    def test_the_same_checks_are_no_drift(self) -> None:
        drift, report = self.report(self.branch(sorted(EXPECTED_REQUIRED_CONTEXTS)))
        self.assertFalse(drift, report)
        self.assertIn("No drift detected", report)

    def test_a_changed_name_is_drift_in_both_directions(self) -> None:
        live = sorted(EXPECTED_REQUIRED_CONTEXTS - {"macos"} | {"mac"})
        drift, report = self.report(self.branch(live))
        self.assertTrue(drift)
        self.assertRegex(report, r"Missing on GitHub[^\n]*\n- `macos`")
        self.assertRegex(report, r"Extra on GitHub[^\n]*\n- `mac`")

    def test_a_read_without_an_answer_is_drift_and_never_an_empty_list(self) -> None:
        for branch in (None, {"protected": True}, {"protected": True, "protection": {"enabled": True}},
                       {"message": "Not Found"}):
            with self.subTest(branch=branch):
                drift, report = self.report(branch)
                self.assertTrue(drift)
                self.assertIn("Could not read classic branch protection", report)

    def test_an_unprotected_branch_is_drift_and_not_a_failed_read(self) -> None:
        drift, report = self.report({"protected": False})
        self.assertTrue(drift)
        self.assertNotIn("Could not read", report)


if __name__ == "__main__":
    unittest.main(verbosity=2)
