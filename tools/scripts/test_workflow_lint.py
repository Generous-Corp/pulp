#!/usr/bin/env python3
"""Static regression tests for .github/workflows/workflow-lint.yml.

The workflow lint gate is the first release-watchdog layer: it must run
on CI-definition changes and keep the three local checks that catch
workflow-file failures before merge.

It also owns the fleet-wide action-pin invariant below: GitHub retires a
runtime under an action's old major, and the resulting deprecation
annotation is only visible on a real run, so a drifting pin is otherwise
found by reading warnings rather than by a gate.

Run:
    python3 tools/scripts/test_workflow_lint.py
"""

from __future__ import annotations

import re
import tempfile
import unittest
from pathlib import Path

import yaml

from required_check_machinery import CONTEXT_PRODUCERS, required_contexts


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
WORKFLOW = REPO_ROOT / ".github" / "workflows" / "workflow-lint.yml"
ACTIONLINT_CONFIG = REPO_ROOT / ".github" / "actionlint.yaml"
STEWARD_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "shipyard-merge-steward.yml"


SCOPE_PATHS = REPO_ROOT / "tools" / "ci" / "workflow_lint_paths.txt"


def _scope_paths() -> list[str]:
    lines = SCOPE_PATHS.read_text(encoding="utf-8").splitlines()
    return [line.split("#", 1)[0].strip() for line in lines if line.split("#", 1)[0].strip()]


def _workflow_text() -> str:
    return WORKFLOW.read_text(encoding="utf-8")


def _find_step(text: str, name: str) -> str:
    pattern = re.compile(
        rf"^\s{{6}}-\s+name:\s+{re.escape(name)}\s*\n"
        r"([\s\S]*?)(?=^\s{6}-\s+(?:name:|uses:)|\Z)",
        re.MULTILINE,
    )
    match = pattern.search(text)
    if not match:
        raise AssertionError(f"could not find workflow step named {name!r}")
    return match.group(0)


def _find_uses_step(text: str, uses: str) -> str:
    # Keep the test bound to the requested major while allowing Dependabot's
    # full semver action pins (for example, v7.0.1) to advance within it.
    ref_pattern = re.escape(uses)
    if re.search(r"@v\d+$", uses):
        ref_pattern += r"(?:\.\d+(?:\.\d+)?)?"
    pattern = re.compile(
        rf"^\s{{6}}-\s+uses:\s+{ref_pattern}\s*\n"
        r"([\s\S]*?)(?=^\s{6}-\s+(?:name:|uses:)|\Z)",
        re.MULTILINE,
    )
    match = pattern.search(text)
    if not match:
        raise AssertionError(f"could not find workflow uses step {uses!r}")
    return match.group(0)


FORBIDDEN_PULL_REQUEST_TYPES = {"edited", "labeled"}
# The existing version gate revalidates PR titles on edits.
EDITED_EXCEPTIONS = {".github/workflows/version-skill-check.yml"}


def _job_produces(key: str, job: object, context: str) -> bool:
    """True when a job's key or display name is, or can evaluate to, the context."""
    if key == context:
        return True
    if not isinstance(job, dict):
        return False
    name = job.get("name")
    if not isinstance(name, str):
        return False
    return name == context or (
        "${{" in name and f"'{context}'" in name
    )


def workflows_producing(repo: Path, contexts: list[str]) -> dict[str, set[str]]:
    """Map each workflow file under .github/workflows to the contexts its jobs produce."""
    found: dict[str, set[str]] = {}
    for file in sorted((repo / ".github" / "workflows").glob("*.y*ml")):
        workflow = yaml.load(file.read_text(encoding="utf-8"), Loader=yaml.BaseLoader)
        jobs = workflow.get("jobs") if isinstance(workflow, dict) else None
        if not isinstance(jobs, dict):
            continue
        for context in contexts:
            if any(_job_produces(k, j, context) for k, j in jobs.items()):
                found.setdefault(file.relative_to(repo).as_posix(), set()).add(context)
    return found


def unregistered_producers(repo: Path, contexts: list[str]) -> list[str]:
    """Workflows that produce a required context but are not in CONTEXT_PRODUCERS."""
    missing = [f"context {c!r} has no CONTEXT_PRODUCERS entry" for c in contexts
               if c not in CONTEXT_PRODUCERS]
    for path, produced in workflows_producing(repo, contexts).items():
        for context in sorted(produced):
            if path not in CONTEXT_PRODUCERS.get(context, ()):
                missing.append(f"{path} produces {context!r} but is not registered")
    return missing


def forbidden_pull_request_types(path: str, workflow: object) -> set[str]:
    """Forbidden on.pull_request activity types, raising ValueError on a malformed shape.

    An omitted `types`, a bare `pull_request` event (string or list shorthand)
    and a null mapping are valid and carry no explicit types.
    """
    if not isinstance(workflow, dict) or "on" not in workflow:
        raise ValueError(f"{path}: workflow has no `on` mapping")
    triggers = workflow["on"]
    if isinstance(triggers, (str, list)):
        return set()
    if not isinstance(triggers, dict):
        raise ValueError(f"{path}: `on` must be a string, list or mapping")
    if "pull_request" not in triggers:
        return set()
    pull_request = triggers["pull_request"]
    if pull_request is None or pull_request == "":
        return set()
    if not isinstance(pull_request, dict):
        raise ValueError(f"{path}: on.pull_request must be a mapping or empty")
    if "types" not in pull_request:
        return set()
    types = pull_request["types"]
    if not isinstance(types, list) or not all(isinstance(t, str) for t in types):
        raise ValueError(f"{path}: on.pull_request.types must be a list of strings")
    forbidden = FORBIDDEN_PULL_REQUEST_TYPES.intersection(types)
    if path in EDITED_EXCEPTIONS:
        forbidden.discard("edited")
    return forbidden


def _load(text: str) -> object:
    return yaml.load(text, Loader=yaml.BaseLoader)


class RequiredWorkflowTriggerTests(unittest.TestCase):
    def test_no_new_edited_or_labeled_pull_request_triggers(self) -> None:
        contexts = required_contexts(REPO_ROOT)
        self.assertTrue(contexts, "missing required contexts in the main ruleset")
        self.assertEqual(unregistered_producers(REPO_ROOT, contexts), [])
        workflows = {
            path for context in contexts for path in CONTEXT_PRODUCERS[context]
        }
        for path in sorted(workflows):
            with self.subTest(workflow=path):
                workflow = _load((REPO_ROOT / path).read_text(encoding="utf-8"))
                forbidden = forbidden_pull_request_types(path, workflow)
                self.assertFalse(
                    forbidden,
                    f"{path}: forbidden on.pull_request.types {sorted(forbidden)}. "
                    "Use a synchronize push to revalidate a retargeted pull request.",
                )

    def test_unregistered_producer_of_a_required_context_is_found(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            workflows = repo / ".github" / "workflows"
            workflows.mkdir(parents=True)
            (workflows / "rogue.yml").write_text(
                "on:\n  pull_request:\n    types: [edited]\n"
                "jobs:\n  gate:\n    name: drift-fast\n    runs-on: x\n",
                encoding="utf-8",
            )
            (workflows / "expr.yml").write_text(
                "on: pull_request\njobs:\n  g:\n"
                "    name: ${{ cond && 'macos' || 'macos-unused' }}\n    runs-on: x\n",
                encoding="utf-8",
            )
            problems = unregistered_producers(repo, ["drift-fast", "macos", "brand-new"])
            self.assertIn(
                ".github/workflows/rogue.yml produces 'drift-fast' but is not registered",
                problems,
            )
            self.assertIn(
                ".github/workflows/expr.yml produces 'macos' but is not registered",
                problems,
            )
            self.assertIn("context 'brand-new' has no CONTEXT_PRODUCERS entry", problems)

    def test_registry_matches_real_producers_of_every_context(self) -> None:
        contexts = required_contexts(REPO_ROOT)
        for context in contexts:
            for path in CONTEXT_PRODUCERS[context]:
                self.assertTrue((REPO_ROOT / path).is_file(), path)

    def test_scalar_or_malformed_types_are_rejected(self) -> None:
        path = ".github/workflows/x.yml"
        for text in (
            "on:\n  pull_request:\n    types: edited\n",
            "on:\n  pull_request:\n    types: {edited: true}\n",
            "on:\n  pull_request:\n    types: [[edited]]\n",
            "on:\n  pull_request: edited\n",
            "on:\n  pull_request: [edited]\n",
            "name: no triggers\n",
        ):
            with self.subTest(text=text), self.assertRaises(ValueError):
                forbidden_pull_request_types(path, _load(text))

    def test_valid_shapes_and_forbidden_lists(self) -> None:
        path = ".github/workflows/x.yml"
        for text in (
            "on: pull_request\n",
            "on: [pull_request, push]\n",
            "on:\n  pull_request:\n",
            "on:\n  pull_request:\n    branches: [main]\n",
            "on:\n  pull_request:\n    types: [opened, synchronize]\n",
            "on:\n  push:\n",
        ):
            with self.subTest(text=text):
                self.assertEqual(forbidden_pull_request_types(path, _load(text)), set())
        for types in ("[edited]", "[opened, labeled]"):
            found = forbidden_pull_request_types(
                path, _load(f"on:\n  pull_request:\n    types: {types}\n")
            )
            self.assertTrue(found, types)

    def test_version_gate_keeps_its_edited_exception_only(self) -> None:
        workflow = _load("on:\n  pull_request:\n    types: [edited, labeled]\n")
        self.assertEqual(
            forbidden_pull_request_types(".github/workflows/version-skill-check.yml", workflow),
            {"labeled"},
        )


class WorkflowLintWorkflowTests(unittest.TestCase):
    def setUp(self) -> None:
        self.assertTrue(WORKFLOW.exists(), f"missing workflow: {WORKFLOW}")
        self.text = _workflow_text()

    def test_trigger_scope_covers_workflow_and_action_changes(self) -> None:
        # The triggers carry no paths filter (a required check must report on
        # every event); the scope list lives in tools/ci/workflow_lint_paths.txt
        # and tools/ci/test_workflow_lint_scope.py holds the trigger shape.
        self.assertRegex(self.text, r"(?m)^on:\s*$")
        self.assertRegex(self.text, r"(?m)^\s{2}pull_request:\s*$")
        self.assertRegex(self.text, r"(?m)^\s{2}merge_group:\s*$")
        self.assertRegex(self.text, r"(?m)^\s{2}push:\s*$")
        self.assertRegex(self.text, r"(?m)^\s{4}branches:\s*\[main\]\s*$")
        self.assertNotRegex(self.text, r"(?m)^\s{4}paths(-ignore)?:")

        path_patterns = _scope_paths()
        for path in (
            ".github/actionlint.yaml",
            ".github/workflows/**",
            ".github/actions/**",
            "tools/shipyard.toml",
            "tools/scripts/fetch_skia_for_release.py",
            "tools/scripts/test_fetch_skia_for_release.py",
            "tools/scripts/test_fetch_skia_for_release_extra.py",
            "tools/scripts/verify_skia_m153_capabilities.py",
            "tools/scripts/test_verify_skia_m153_capabilities.py",
            "tools/build-skia.sh",
            "tools/scripts/test_build_skia_source_pin.py",
            "tools/deps/validate_render_update.py",
            "tools/deps/test_validate_render_update.py",
            "tools/deps/validate_hosts.py",
            "tools/deps/test_validate_hosts.py",
            "tools/ci/pulp-worktree.sh",
            "tools/ci/test_pulp_worktree_cache_env.py",
            "tools/ci/test_pulp_worktree_gc.py",
        ):
            self.assertIn(path, path_patterns, path)

    def test_actionlint_knows_the_self_hosted_runner_labels(self) -> None:
        self.assertTrue(
            ACTIONLINT_CONFIG.exists(),
            f"missing actionlint config: {ACTIONLINT_CONFIG}",
        )
        config = ACTIONLINT_CONFIG.read_text(encoding="utf-8")
        self.assertRegex(config, r"(?m)^self-hosted-runner:\s*$")
        self.assertRegex(config, r"(?m)^\s{2}labels:\s*$")
        self.assertRegex(config, r"(?m)^\s{4}-\s+pulp-build\s*$")
        self.assertRegex(config, r"(?m)^\s{4}-\s+pulp-build-vm\s*$")
        self.assertRegex(config, r"(?m)^\s{4}-\s+pulp-build-merge-group\s*$")

    def test_workflow_lint_gate_runs_this_regression_suite(self) -> None:
        self.assertIn(
            "python3 tools/scripts/test_workflow_lint.py",
            self.text,
        )

    def test_every_named_path_and_invoked_script_exists(self) -> None:
        # A deleted script that stays listed here is silent twice over: its
        # trigger path can never match, and its `python3 <script>` line fails
        # only after the gate has already been skipped on the PR that deleted it.
        named: set[str] = {
            entry for entry in _scope_paths() if not any(ch in entry for ch in "*?[!")
        }
        invoked = set(
            re.findall(r"python3\s+((?:tools|scripts)/[\w./-]+\.py)", self.text)
        )
        # Controls: both collections must be populated, or a parser change
        # would turn this check into one that inspects nothing.
        self.assertGreater(len(named), 50)
        self.assertGreater(len(invoked), 20)
        missing = sorted(
            path for path in named | invoked if not (REPO_ROOT / path).exists()
        )
        self.assertEqual(missing, [], "workflow-lint.yml names paths that do not exist")

    def test_workflow_has_minimal_permissions_and_concurrency(self) -> None:
        self.assertRegex(
            self.text,
            r"(?m)^permissions:\s*\n\s{2}contents:\s*read\s*$",
        )
        self.assertRegex(
            self.text,
            r"(?m)^concurrency:\s*\n"
            r"\s{2}group:\s*workflow-lint-\$\{\{\s*github\.ref\s*\}\}\s*\n"
            r"\s{2}cancel-in-progress:\s*true\s*$",
        )

    def test_every_job_inherits_or_declares_token_permissions(self) -> None:
        missing: list[str] = []
        workflows = sorted(
            (REPO_ROOT / ".github" / "workflows").glob("*.y*ml")
        )
        for path in workflows:
            value = yaml.safe_load(path.read_text(encoding="utf-8"))
            if value.get("permissions") is not None:
                continue
            for job_name, job in value.get("jobs", {}).items():
                if job.get("permissions") is None:
                    missing.append(f"{path.name}:{job_name}")
        self.assertEqual(
            missing,
            [],
            "jobs inherit repository-default token permissions: "
            + ", ".join(missing),
        )

    def test_lint_job_runs_on_github_ubuntu_with_checkout_and_python(self) -> None:
        self.assertRegex(self.text, r"(?m)^\s{2}lint:\s*$")
        self.assertRegex(self.text, r"(?m)^\s{4}runs-on:\s*ubuntu-latest\s*$")
        self.assertIn("yamllint + actionlint + structural parse", self.text)

        checkout = _find_uses_step(self.text, "actions/checkout@v7")
        self.assertRegex(checkout, r"(?m)^\s{10}fetch-depth:\s*1\s*$")

        setup_python = _find_step(self.text, "Set up Python")
        # The major lives in ActionMajorPinTests so a routine action bump
        # touches one invariant instead of every workflow assertion.
        self.assertRegex(setup_python, r"uses: actions/setup-python@v\d+")
        self.assertRegex(setup_python, r"(?m)^\s{10}python-version:\s*'3\.12'\s*$")

    def test_yamllint_step_uses_pinned_local_workflow_lint(self) -> None:
        step = _find_step(self.text, "yamllint")
        self.assertIn("set -euo pipefail", step)
        self.assertIn("yamllint==1.35.1", step)
        self.assertIn("yamllint --no-warnings -d 'relaxed' .github/workflows/", step)

    def test_structural_parse_checks_all_workflow_yaml_files(self) -> None:
        step = _find_step(self.text, "Structural YAML parse")
        self.assertIn("set -euo pipefail", step)
        self.assertIn("pyyaml>=6", step)
        self.assertIn("yaml.safe_load", step)
        self.assertIn("pathlib.Path('.github/workflows').rglob('*.yml')", step)
        self.assertIn("pathlib.Path('.github/workflows').rglob('*.yaml')", step)
        self.assertIn("except yaml.YAMLError", step)
        self.assertIn("sys.exit(1)", step)
        self.assertIn("structural parse OK", step)

    def test_release_regression_tests_remain_in_lint_gate(self) -> None:
        step = _find_step(self.text, "Release-pipeline regression tests (#720, #1962, #2467)")
        self.assertIn("python3 tools/scripts/test_ctest_nonruns.py", step)
        for path in ("tools/scripts/ctest_nonruns.py", "tools/scripts/test_ctest_nonruns.py"):
            self.assertIn(path, _scope_paths())
        self.assertIn("set -euo pipefail", step)
        self.assertIn(
            "python3 tools/scripts/test_release_workflow_test_step.py",
            step,
        )
        self.assertIn(
            "python3 tools/scripts/test_workflow_build_dirs.py",
            step,
        )
        self.assertIn(
            "python3 tools/scripts/test_build_workflow.py",
            step,
        )
        self.assertIn(
            "python3 tools/scripts/test_visual_python_deps_step.py",
            step,
        )
        self.assertIn(
            "python3 tools/scripts/test_build_macos_workflow_dispatch.py",
            step,
        )
        self.assertIn(
            "python3 tools/scripts/test_fetch_skia_for_release.py",
            step,
        )
        self.assertIn(
            "python3 tools/scripts/test_fetch_skia_for_release_extra.py",
            step,
        )
        self.assertIn(
            "python3 tools/scripts/test_preamble_python_stable_cwd.py",
            step,
        )
        self.assertIn(
            "python3 tools/ci/test_pulp_worktree_cache_env.py",
            step,
        )
        self.assertIn(
            "python3 tools/ci/test_pulp_worktree_gc.py",
            step,
        )

    def test_dependabot_tracks_github_actions(self) -> None:
        config = REPO_ROOT / ".github" / "dependabot.yml"
        self.assertTrue(config.exists(), f"missing Dependabot config: {config}")
        value = yaml.safe_load(config.read_text(encoding="utf-8"))
        self.assertEqual(value.get("version"), 2)
        updates = value.get("updates", [])
        self.assertIn(
            {"package-ecosystem": "github-actions", "directory": "/"},
            [{k: item.get(k) for k in ("package-ecosystem", "directory")} for item in updates],
        )

    def test_actionlint_step_keeps_core_actionlint_enabled(self) -> None:
        step = _find_step(self.text, "actionlint")
        self.assertIn("uses: raven-actions/actionlint@3d39aea434753780c3b3d4a1a31c854b4dbf49d7 # v2.2.0", step)
        self.assertRegex(step, r"(?m)^\s{10}matcher:\s*true\s*$")
        self.assertRegex(step, r"(?m)^\s{10}shellcheck:\s*false\s*$")
        self.assertRegex(step, r"(?m)^\s{10}pyflakes:\s*false\s*$")
        self.assertRegex(step, r"(?m)^\s{10}flags:\s*''\s*$")


class ActionMajorPinTests(unittest.TestCase):
    """Every workflow must agree on one non-retired major per action.

    A split pin is the failure mode that actually happens: a new workflow
    copies a current pin while the older ones keep an obsolete major, and
    the deprecation surfaces only as a warning annotation on a live run.
    Comparing the pins against each other catches the drift without this
    test needing to know GitHub's current runtime deprecation schedule.
    """

    #: Minimum major per action, raised as GitHub retires the runtime under
    #: the previous one. `setup-python` moved to 6 when v5 was forced onto
    #: Node 24 and started emitting a Node 20 deprecation annotation.
    MINIMUM_MAJOR = {"setup-python": 6}

    def _pins(self) -> dict[str, dict[str, set[int]]]:
        found: dict[str, dict[str, set[int]]] = {}
        pattern = re.compile(r"uses:\s*actions/([a-z0-9-]+)@v(\d+)")
        for workflow in sorted((REPO_ROOT / ".github" / "workflows").rglob("*.yml")):
            for action, major in pattern.findall(workflow.read_text(encoding="utf-8")):
                found.setdefault(action, {}).setdefault(workflow.name, set()).add(int(major))
        return found

    def test_setup_python_is_pinned_above_the_retired_major(self) -> None:
        pins = self._pins()
        for action, minimum in self.MINIMUM_MAJOR.items():
            with self.subTest(action=action):
                usage = pins.get(action)
                self.assertIsNotNone(usage, f"no workflow uses actions/{action}")
                stale = {
                    name: sorted(majors)
                    for name, majors in usage.items()
                    if any(major < minimum for major in majors)
                }
                self.assertEqual(
                    stale,
                    {},
                    f"actions/{action} must be pinned to v{minimum} or newer; "
                    f"stale pins: {stale}",
                )

    def test_setup_python_major_does_not_split_across_workflows(self) -> None:
        usage = self._pins().get("setup-python") or {}
        majors = sorted({major for majors in usage.values() for major in majors})
        self.assertEqual(
            len(majors),
            1,
            f"actions/setup-python is pinned to more than one major: {majors}",
        )

    def test_merge_steward_workflow_is_a_manual_diagnostic(self) -> None:
        # The local steward tick on the mutation machine is the single
        # admission writer; this workflow must not race it on a schedule.
        text = STEWARD_WORKFLOW.read_text(encoding="utf-8")
        document = yaml.load(text, Loader=yaml.BaseLoader)
        self.assertNotIn("schedule", document["on"])
        self.assertIn("workflow_dispatch", document["on"])
        # Read-only: no apply input, no --apply, no write-scoped token.
        self.assertNotIn("inputs", document["on"]["workflow_dispatch"] or {})
        self.assertNotIn("--apply", text)
        self.assertNotIn(": write", text)
        self.assertNotIn("github.event_name == 'schedule'", text)
        self.assertIn("runner steward --repo", text)
        self.assertIn("--arm-unqueued", text)
        self.assertNotIn("dispatch_recovery", text)
        self.assertNotIn("shipyard-merge-steward.yml",
                         (REPO_ROOT / ".github" / "schedule-backstop.json").read_text(encoding="utf-8"))
        self.assertIn("actions: read", text)
        self.assertIn("actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1", text)
        self.assertIn("actions/upload-artifact@cf430e030ddbb5b0abf93d22962f4752f3646cd9", text)
        self.assertEqual(text.count("run_steward_with_retry()"), 1)

if __name__ == "__main__":
    unittest.main(verbosity=2)
