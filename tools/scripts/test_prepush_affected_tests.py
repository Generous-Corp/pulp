#!/usr/bin/env python3
"""Controls for planning and running the pre-push affected tests."""
from __future__ import annotations

import contextlib
import io
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import prepush_affected_tests as gate
import affected_targets
import changed_surface_inventory as inventory

ROOT = Path(__file__).resolve().parents[2]
L4_PATHS = [
    ".agents/skills/ci/SKILL.md",
    ".github/workflows/build.yml",
    "docs/guides/local-ci.md",
    "tools/ci/release_configure_matrix.py",
    "tools/scripts/release_artifact_contents.py",
    "tools/scripts/release_build_matrix.py",
    "tools/scripts/test_release_build_matrix.py",
    "tools/scripts/test_workflow_build_dirs.py",
]
L4_TESTS = {
    "tools/ci/test_release_configure_matrix.py",
    "tools/scripts/test_release_artifact_contents.py",
    "tools/scripts/test_release_build_matrix.py",
    "tools/scripts/test_workflow_build_dirs.py",
}


class PrepushAffectedTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.build = self.root / "build-gate"
        self.build.mkdir()
        (self.build / "CMakeCache.txt").write_text("CMAKE_GENERATOR:INTERNAL=Ninja\n")
        (self.build / "CTestTestfile.cmake").touch()
        (self.build / "build.ninja").touch()

    def test_finds_the_current_gate_tree_next_to_empty_build(self) -> None:
        (self.root / "build").mkdir()
        self.assertEqual(gate.find_build(self.root, None), self.build)
        self.assertEqual(gate.find_build(self.root, "build-gate"), self.build)
        self.assertIsNone(gate.find_build(self.root, "build-empty"))

    def test_no_configured_tree_is_not_checked(self) -> None:
        (self.build / "CTestTestfile.cmake").unlink()
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(gate.main(["--root", str(self.root)]), 77)

    def test_runs_l4_scripts_from_a_gate_tree_without_pulp(self) -> None:
        for path in L4_PATHS + sorted(L4_TESTS):
            file = self.root / path
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text("")
        config = self.root / ".shipyard"
        config.mkdir()
        for name in ("config.toml", "changed-surface-families.toml"):
            (config / name).symlink_to(ROOT / ".shipyard" / name)
        workflow = self.root / ".github/workflows/workflow-lint.yml"
        workflow.symlink_to(ROOT / ".github/workflows/workflow-lint.yml")
        families = affected_targets.policy_families(self.root)
        _, broad = inventory.family_projection(families, L4_PATHS)
        self.assertEqual(broad, {
            "pulp-cli", "pulp-control-broker", "pulp-design-ir-observe",
            "pulp-editor-ab-fixture", "pulp-editor-ab-probe", "pulp-host-lane-probe",
            "pulp-import-design", "pulp-test-native-metal-audio-comparator",
            "pulp-timeline-schema-emit",
        })
        model = inventory.CodeModel({
            name: inventory.Target(name, "EXECUTABLE", "test", "test", [],
                                   artifacts=[str(self.build / name)])
            for name in broad
        }, str(self.root), str(self.build))
        entries = [
            inventory.CTestEntry("unrelated compiled test", [str(self.build / "pulp-cli")], {}),
        ]
        baseline = inventory.project_affected(model, L4_PATHS, [], {}, entries, 1.0,
                                              families=families)
        self.assertEqual(baseline.targets, sorted(broad))
        error = io.StringIO()
        with (patch.object(inventory, "codemodel_reply_available", return_value=True),
              patch.object(inventory, "load_codemodel_targets", return_value=model),
              patch.object(inventory, "load_projection_ctest_entries", return_value=entries),
              patch.object(inventory, "changed_files", return_value=(L4_PATHS, [], None)),
              patch.object(inventory, "_test_cmake_texts", return_value={}),
              patch.object(gate, "subprocess") as process,
              patch("pr_head_affected_tests.diff_paths", return_value=L4_PATHS),
              contextlib.redirect_stderr(error)):
            self.assertEqual(gate.main(["--root", str(self.root)]), 0)
        # The real workflow runner launches all four scripts. The pre-push
        # wrapper must never invoke pulp or a compiled CTest in this plan.
        process.run.assert_not_called()
        self.assertIn("plan=0 targets/4 tests source=family", error.getvalue())

    def test_policy_target_does_not_compile_for_source_only_fixture(self) -> None:
        artifact = self.build / "irrelevant"
        model = inventory.CodeModel({
            "irrelevant": inventory.Target("irrelevant", "EXECUTABLE", "", "", [],
                                           artifacts=[str(artifact)]),
        }, str(self.root), str(self.build))
        path = "tools/scripts/check.py"
        entries = [
            inventory.CTestEntry("check", ["python3", str(self.root / path)],
                                 {"FIXTURES_REQUIRED": ["data"]}),
            inventory.CTestEntry("setup", ["sh", str(self.root / "test/setup.sh")],
                                 {"FIXTURES_SETUP": ["data"]}),
        ]
        families = [{"name": "checks", "paths": [path], "build_targets": ["irrelevant"]}]
        plan = inventory.project_affected(model, [path], [], {}, entries, 1.0, families=families)
        self.assertEqual(plan.targets, ["irrelevant"])
        with (patch.object(gate, "find_build", return_value=self.build),
              patch.object(inventory, "project_working_diff", return_value=plan),
              patch("pr_head_affected_tests.diff_paths", return_value=[path]),
              patch.object(gate, "run_script_tests", return_value=0, create=True) as run,
              patch.object(gate.subprocess, "run") as process):
            self.assertEqual(gate.main(["--root", str(self.root)]), 0)
        run.assert_called_once_with(self.root, self.build, ["check", "setup"], [], 600.0, 4)
        process.assert_not_called()

        entries.append(inventory.CTestEntry(
            "cleanup", [str(artifact)], {"FIXTURES_CLEANUP": ["data"]},
        ))
        compiled = inventory.project_affected(model, [path], [], {}, entries, 1.0, families=families)
        self.assertEqual(compiled.test_targets, ["irrelevant"])
        self.assertEqual(compiled.tests, ["check", "cleanup", "setup"])
        self.assertEqual(compiled.target_sources, ["family", "fixture"])

    def test_named_compiled_requirement_refuses_gate_tree(self) -> None:
        error = io.StringIO()
        with patch.object(gate.subprocess, "run") as run, contextlib.redirect_stderr(error):
            self.assertEqual(gate.build_affected_targets(self.root, self.build, ["required"]), 78)
        run.assert_not_called()
        self.assertIn(
            "NOT CHECKED: needs 1 compiled target(s): required; build on a build host or push from one",
            error.getvalue(),
        )

    def test_build_receives_only_the_requested_targets(self) -> None:
        build = self.root / "build"
        with patch.object(gate.subprocess, "run", return_value=subprocess.CompletedProcess([], 0)) as run:
            self.assertEqual(gate.build_affected_targets(self.root, build, ["required"]), 0)
        run.assert_called_once_with(
            ["pulp", "build", "--target", "required"], cwd=self.root, check=False,
            env={**os.environ, "PULP_BUILD_DIR": str(build)},
        )

    def test_build_failure_does_not_forward_the_commands_exit_code(self) -> None:
        build = self.root / "build"
        for code in (1, 77, 78):
            with self.subTest(code=code):
                outcome = subprocess.CompletedProcess([], code)
                with patch.object(gate.subprocess, "run", return_value=outcome):
                    with contextlib.redirect_stderr(io.StringIO()):
                        self.assertEqual(gate.build_affected_targets(self.root, build, ["required"]), 2)

    def test_missing_pulp_binary_is_unbuilt(self) -> None:
        with patch.object(gate.subprocess, "run", side_effect=FileNotFoundError("pulp")):
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(gate.build_affected_targets(
                    self.root, self.root / "build", ["required"]), 2)


if __name__ == "__main__":
    unittest.main()
