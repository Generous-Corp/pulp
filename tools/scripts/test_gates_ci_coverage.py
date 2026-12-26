#!/usr/bin/env python3
"""Check required CI coverage and exercise both opt-in gates flags."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/ci"))

import ci_covered_suites as coverage
import source_selftests as lane
from required_check_machinery import CONTEXT_PRODUCERS, required_contexts

WORKFLOWS = ROOT / ".github/workflows"
SCOPE_CONDITION = "needs.scope.outputs.run == 'true'"
DRIFT_CONDITIONS = {"steps.scope.outputs.mode != 'source'", "steps.scope.outputs.mode == 'source'"}


class CICoverageParityTests(unittest.TestCase):
    def test_sdk_policy_checks_the_event_candidate_against_the_resolved_base(self):
        workflow = yaml.load((WORKFLOWS / "version-skill-check.yml").read_text(encoding="utf-8"),
                             Loader=yaml.BaseLoader)
        for event in ("pull_request", "merge_group"):
            self.assertIn(event, workflow["on"])
        steps = workflow["jobs"]["version-skill-check"]["steps"]
        checkout = next(i for i, step in enumerate(steps)
                        if step.get("uses", "").startswith("actions/checkout@"))
        self.assertEqual(steps[checkout]["with"]["fetch-depth"], "0")
        base = next(i for i, step in enumerate(steps) if step.get("id") == "base")
        self.assertIn("tools/scripts/ci_diff_base.py", steps[base]["run"])
        install = next(i for i, step in enumerate(steps) if "PyYAML==" in step.get("run", ""))
        [check] = [i for i, step in enumerate(steps)
                   if "python3 tools/scripts/sdk_public_surface_check.py" in step.get("run", "")]
        self.assertLess(checkout, base)
        self.assertLess(base, check)
        self.assertLess(install, check)
        for i in (checkout, base, install, check):
            self.assertNotIn("if", steps[i])
            self.assertNotIn("continue-on-error", steps[i])
        script = steps[check]["run"].replace("\\\n", " ")
        self.assertEqual([" ".join(line.split()) for line in script.strip().splitlines()], [
            'test "$(git rev-parse --verify HEAD)" = "$GITHUB_SHA"',
            'python3 tools/scripts/sdk_public_surface_check.py '
            '--base "${{ steps.base.outputs.ref }}" --candidate HEAD',
        ])

    def test_sync_job_installs_yaml_before_coverage_suite(self):
        workflow = yaml.load((WORKFLOWS / "version-skill-check.yml").read_text(encoding="utf-8"),
                             Loader=yaml.BaseLoader)
        steps = workflow["jobs"]["version-skill-check"]["steps"]
        install = next(i for i, step in enumerate(steps)
                       if "pip install" in step.get("run", "") and "PyYAML==6.0.2" in step["run"])
        suite = next(i for i, step in enumerate(steps)
                     if "python3 tools/scripts/test_gates_ci_coverage.py" in step.get("run", ""))
        self.assertLess(install, suite)
        self.assertNotIn("if", steps[install])
        self.assertNotIn("continue-on-error", steps[install])

    def test_required_suites_match_their_workflows(self):
        required = set(required_contexts(ROOT))
        selections = {"manifest": lane.MANIFEST, "sync-job": lane.SYNC_PARITY,
                      "pr-fast": lane.DRIFT_FAST_MANIFEST, "workflow-lint": lane.WORKFLOW_LINT}
        for name, suite in coverage.load_suites().items():
            with self.subTest(suite=name):
                self.assertIn(suite["context"], required)
                self.assertEqual(ROOT / suite["selection"], selections[name])
                self.assertIn(".github/workflows/" + suite["workflow"], CONTEXT_PRODUCERS[suite["context"]])
                workflow = yaml.load((WORKFLOWS / suite["workflow"]).read_text(encoding="utf-8"),
                                     Loader=yaml.BaseLoader)
                self.check_workflow(name, suite, workflow)

    def check_workflow(self, name, suite, workflow):
        self.assertIn("pull_request", workflow["on"])
        event = workflow["on"]["pull_request"] or {}
        self.assertFalse(set(event) - {"branches", "types"}, event)
        self.assertIn("main", event.get("branches", ["main"]))
        self.assertTrue({"opened", "synchronize", "reopened"} <= set(
            event.get("types", ("opened", "synchronize", "reopened"))))
        jobs = workflow["jobs"]
        required = jobs[suite["required_job"]]
        self.assertEqual(required["name"], suite["context"])
        self.assertEqual(required.get("if"), None if name == "pr-fast" else "always()")
        self.assertNotIn("continue-on-error", required)
        for job_id, commands in suite["commands"].items():
            job = jobs[job_id]
            self.assertTrue(job is required or job_id in required["needs"])
            self.assertNotIn("continue-on-error", job)
            self.assertEqual(job.get("if"), SCOPE_CONDITION if name == "workflow-lint" else None)
            conditions = set()
            for command in commands:
                matches = [step for step in job["steps"]
                           if command in {line.strip() for line in step.get("run", "").splitlines()}]
                self.assertEqual(len(matches), 1, command)
                self.assertNotIn("continue-on-error", matches[0])
                conditions.add(matches[0].get("if"))
            self.assertEqual(conditions, DRIFT_CONDITIONS if name == "pr-fast" else {None})

        if name == "workflow-lint":
            # The local selector reads Python commands from the whole workflow.
            # Every one must live in a job the required verdict checks in scope.
            scope_checkout = next(step for step in jobs["scope"]["steps"] if "uses" in step)
            self.assertIn(suite["scope"], scope_checkout["with"]["sparse-checkout"].splitlines())
            self.assertEqual(scope_checkout["with"]["ref"], "${{ github.event.repository.default_branch }}")
            commands = {line.strip().removeprefix("python3 ") for job_id in suite["commands"]
                        for step in jobs[job_id]["steps"]
                        if step.get("if") in (None, "${{ !cancelled() }}") and "continue-on-error" not in step
                        for line in step.get("run", "").splitlines() if line.strip().startswith("python3 ")}
            local = lane.workflow_entries(WORKFLOWS / suite["workflow"])
            self.assertTrue(local)
            self.assertLessEqual({entry["name"] for entry in local}, commands)

    def test_a_removed_required_command_fails_parity(self):
        suite = coverage.load_suites()["sync-job"]
        original = (WORKFLOWS / suite["workflow"]).read_text(encoding="utf-8")
        mutated = yaml.load(original.replace("python3 tools/scripts/test_gates.py",
                                             "python3 tools/scripts/another_suite.py"), Loader=yaml.BaseLoader)
        with self.assertRaisesRegex(AssertionError, "test_gates.py"):
            self.check_workflow("sync-job", suite, mutated)


class GatesModeTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("PULP_", "GIT_", "LANE_FINISHER_"))}
        self.env["PYTHON"] = sys.executable
        for rel in ("tools/scripts/gates.sh", "tools/scripts/gate_host_policy.sh", "tools/ci/ci_covered_suites.py",
                    "tools/ci/ci_covered_suites.json", "tools/ci/workflow_lint_scope.py",
                    "tools/ci/workflow_lint_paths.txt", "tools/ci/release_path_changed.py"):
            target = self.root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / rel, target)
        for rel in ("tools/scripts/version_bump_check.py", "tools/scripts/skill_sync_check.py",
                    "tools/scripts/sdk_public_surface_check.py",
                    "tools/scripts/versioning.json", "tools/scripts/vellum_boundary_lint.py",
                    "tools/scripts/test_shipyard_pr_watchdog.py",
                    "tools/ui-build/lint/clean_output_lint.py", "tools/ci/source_selftests.json",
                    "tools/ci/sync_job_parity.json", "tools/ci/drift_fast.json", ".github/workflows/workflow-lint.yml"):
            target = self.root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("", encoding="utf-8")
        (self.root / "tools/scripts/gates_preflight.py").write_text("print('preflight reached')\n", encoding="utf-8")
        (self.root / "tools/ci/source_selftests.py").write_text(
            "import sys\nprint('source-selftests: fixture ran ' + ' '.join(sys.argv[1:]))\n", encoding="utf-8")
        self.set_role("light")
        self.git("init", "-q")
        self.commit_all()
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")

    def git(self, *args):
        return subprocess.check_output(["git", "-c", "user.name=Test", "-c", "user.email=test@example.org", *args],
                                       cwd=self.root, env=self.env, text=True, encoding="utf-8").strip()

    def commit_all(self):
        self.git("add", "-A")
        self.git("commit", "-qm", "Fixture")

    def set_role(self, role):
        fake = self.root / "tartci"
        fake.write_text(f"#!/bin/sh\necho TARTCI_SERVES_GATE=1\necho TARTCI_ROLE={role}\n", encoding="utf-8")
        fake.chmod(0o755)
        self.env["PULP_TARTCI_BIN"] = str(fake)

    def run_gates(self, *flags, base="origin/main"):
        return subprocess.run(["bash", "tools/scripts/gates.sh", *flags, base], cwd=self.root,
                              env=self.env, capture_output=True, text=True, encoding="utf-8", timeout=30)

    def test_requires_compiles_before_preflight_unless_exact_head_is_attested(self):
        (self.root / "compile me.cpp").touch()
        self.commit_all()
        self.set_role("dedicated-builder")
        self.env["LANE_FINISHER_COMPILES_ATTESTED"] = self.git("rev-parse", "HEAD^")
        refused = self.run_gates("--require-compiles", "--bootstrap")
        self.assertEqual(refused.returncode, 75, refused.stdout + refused.stderr)
        self.assertIn("NOT CHECKED: compiles", refused.stderr)
        self.assertNotIn("preflight reached", refused.stdout)
        self.assertIn("preflight reached", self.run_gates().stdout)

        self.env["LANE_FINISHER_COMPILES_ATTESTED"] = self.git("rev-parse", "HEAD")
        self.assertIn("preflight reached", self.run_gates("--require-compiles").stdout)
        self.set_role("light")
        del self.env["LANE_FINISHER_COMPILES_ATTESTED"]
        self.assertIn("preflight reached", self.run_gates("--require-compiles").stdout)

    def test_require_compiles_allows_non_compiled_changes_and_rejects_unknown_base(self):
        self.set_role("dev-overflow")
        (self.root / "note.md").touch()
        self.commit_all()
        self.assertIn("preflight reached", self.run_gates("--require-compiles").stdout)
        unknown = self.run_gates("--require-compiles", base="missing-ref")
        self.assertEqual(unknown.returncode, 2, unknown.stderr)
        self.assertNotIn("preflight reached", unknown.stdout)

    def test_local_only_skips_covered_suites_and_still_runs_other_ctest_python(self):
        (self.root / "tools/ci/fixture.py").touch()
        self.commit_all()
        full = self.run_gates()
        local = self.run_gates("--local-only")
        self.assertEqual(full.returncode, 0, full.stderr)
        self.assertEqual(local.returncode, 0, local.stderr)
        self.assertNotIn("skipped: covered by required CI job", full.stderr)
        self.assertEqual(full.stderr.count("fixture ran"), 5)
        self.assertEqual(local.stderr.count("fixture ran"), 1)
        self.assertIn("fixture ran run --ctest-python", local.stderr)
        for suite, context in coverage.CONTEXTS.items():
            self.assertEqual(local.stderr.count(f"{suite}: skipped: covered by required CI job {context}"), 1)

    def test_local_only_keeps_workflow_lint_outside_required_scope(self):
        (self.root / "note.md").touch()
        self.commit_all()
        local = self.run_gates("--local-only")
        self.assertEqual(local.returncode, 0, local.stderr)
        self.assertIn("fixture ran run --workflow", local.stderr)
        self.assertNotIn("workflow-lint: skipped:", local.stderr)

    def test_a_failed_quick_check_skips_the_long_stages_unless_asked(self):
        (self.root / "tools/scripts/vellum_boundary_lint.py").write_text("raise SystemExit(1)\n", encoding="utf-8")
        late = self.root / "tools/scripts/text_encoding_lint.py"
        late.write_text("print('late quick check ran')\n", encoding="utf-8")
        self.commit_all()
        failed = self.run_gates()
        self.assertEqual(failed.returncode, 1, failed.stderr)
        self.assertNotIn("fixture ran", failed.stderr)
        self.assertIn("[long stages] NOT CHECKED", failed.stderr)
        self.assertIn("late quick check ran", failed.stdout + failed.stderr)
        everything = self.run_gates("--keep-going")
        self.assertEqual(everything.returncode, 1, everything.stderr)
        self.assertEqual(everything.stderr.count("fixture ran"), 5)
        self.assertNotIn("[long stages]", everything.stderr)

    def test_failed_generated_manifests_skip_the_suites_after_them_unless_asked(self):
        (self.root / "tools/scripts/gates_script_inputs.py").write_text(
            "print('source-selftests: DRIFT')\nraise SystemExit(1)\n", encoding="utf-8")
        late = self.root / "tools/scripts/text_encoding_lint.py"
        late.write_text("print('late quick check ran')\n", encoding="utf-8")
        self.commit_all()
        failed = self.run_gates()
        self.assertEqual(failed.returncode, 1, failed.stderr)
        self.assertIn("source-selftests: DRIFT", failed.stderr)
        self.assertNotIn("fixture ran", failed.stderr)
        self.assertIn("generated test manifests: fail in", failed.stderr)
        self.assertIn("[long stages] NOT CHECKED: source suites", failed.stderr)
        self.assertIn("gates: failed: generated test manifests\n", failed.stderr)
        self.assertIn("late quick check ran", failed.stdout + failed.stderr)
        everything = self.run_gates("--keep-going")
        self.assertEqual(everything.returncode, 1, everything.stderr)
        self.assertEqual(everything.stderr.count("fixture ran"), 5)
        self.assertNotIn("[long stages]", everything.stderr)


if __name__ == "__main__":
    unittest.main()
