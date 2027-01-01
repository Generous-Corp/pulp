#!/usr/bin/env python3
"""Controls for planning and running the pre-push affected tests."""
from __future__ import annotations

import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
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
class PrepushAffectedTests(unittest.TestCase):
    def setUp(self) -> None:
        clean_env = {k: v for k, v in os.environ.items()
                     if not k.startswith(("LEASED_BUILD_", "PULP_TARTCI_LEASE_", "PULP_GATE_CALLER_LEASE"))
                     and k != gate.selftests.GATES_BUILD_DIR_ENV}
        self.enterContext(patch.dict(os.environ, clean_env, clear=True))
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.build = self.root / "build-gate"
        self.build.mkdir()
        (self.build / "CMakeCache.txt").write_text("CMAKE_GENERATOR:INTERNAL=Ninja\n", encoding="utf-8")
        (self.build / "CTestTestfile.cmake").touch()
        (self.build / "build.ninja").touch()

    def test_finds_the_current_gate_tree_next_to_empty_build(self) -> None:
        self.assertNotIn(gate.selftests.GATES_BUILD_DIR_ENV, os.environ)
        (self.root / "build").mkdir()
        self.assertEqual(gate.find_build(self.root, None), self.build)
        self.assertEqual(gate.find_build(self.root, "build-gate"), self.build)
        self.assertIsNone(gate.find_build(self.root, "build-empty"))

    def test_explicit_requested_build_dir_still_selects_a_foreign_mock(self) -> None:
        foreign = self.root / "foreign-build"
        foreign.mkdir()
        (foreign / "CTestTestfile.cmake").touch()
        self.assertEqual(gate.find_build(self.root, str(foreign)), foreign)

    def test_no_configured_tree_is_not_checked(self) -> None:
        (self.build / "CTestTestfile.cmake").unlink()
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(gate.main(["--root", str(self.root)]), 77)

    def test_runs_l4_policy_tests_from_a_gate_tree_without_pulp(self) -> None:
        config = self.root / ".shipyard"
        config.mkdir()
        for name in ("config.toml", "changed-surface-families.toml"):
            (config / name).symlink_to(ROOT / ".shipyard" / name)
        families = affected_targets.policy_families(self.root)
        policy_tests, broad = inventory.family_projection(families, L4_PATHS)
        self.assertEqual(len(broad), 9)
        self.assertTrue(policy_tests)
        model = inventory.CodeModel({
            name: inventory.Target(name, "EXECUTABLE", "test", "test", [],
                                   artifacts=[str(self.build / name)])
            for name in broad
        }, str(self.root), str(self.build))
        entries = [
            inventory.CTestEntry(name, [sys.executable, str(self.root / "reader.py")], {})
            for name in sorted(policy_tests)
        ]
        entries.append(
            inventory.CTestEntry("unrelated compiled test", [str(self.build / "pulp-cli")], {}))
        index = inventory.artifact_index(model)
        plan = inventory.project_affected(model, L4_PATHS, [], {}, entries, 1.0, families=families)
        self.assertGreaterEqual(len(plan.tests), len(policy_tests))
        owned = {
            target for entry in entries if entry.name in policy_tests
            for target in inventory.command_owners(entry.command, index)
        }
        self.assertEqual(plan.targets, sorted(owned))
        self.assertEqual(set(plan.tests), policy_tests)
        hosted = inventory.project_affected(
            model, L4_PATHS, [], {}, entries, 1.0, families=families, hosted=True)
        self.assertEqual(set(hosted.targets), broad)
        self.assertEqual(set(hosted.tests), policy_tests | {"unrelated compiled test"})
        error = io.StringIO()
        with (patch.object(inventory, "codemodel_reply_available", return_value=True),
              patch.object(inventory, "load_codemodel_targets", return_value=model),
              patch.object(inventory, "load_projection_ctest_entries", return_value=entries),
              patch.object(inventory, "changed_files", return_value=(L4_PATHS, [], None)),
              patch.object(inventory, "_test_cmake_texts", return_value={}),
              patch.object(gate.subprocess, "run") as process,
              patch.object(gate.runner, "run_budgeted",
                           return_value={"passed": sorted(policy_tests)}) as run,
              contextlib.redirect_stderr(error)):
            with patch.dict(os.environ, PULP_TARTCI_LEASE_HELD="1", PULP_BUILD_JOBS="2"):
                self.assertEqual(gate.main(["--root", str(self.root), "--jobs", "99"]), 0)
            self.assertEqual(run.call_args.args[3], 2)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                self.assertEqual(affected_targets.main([
                    "--build-dir", str(self.build), "--source-root", str(self.root), "--json",
                    "--threshold", "1",
                ]), 0)
        process.assert_not_called()
        self.assertEqual(run.call_args.args[:2], (self.build, sorted(policy_tests)))
        self.assertEqual(set(json.loads(output.getvalue())["tests"]), policy_tests)
        self.assertIn(f"plan=0 targets/{len(policy_tests)} tests source=family",
                      error.getvalue())

    def test_unread_script_selects_no_build(self) -> None:
        artifact = self.build / "unrelated"
        model = inventory.CodeModel({
            artifact.name: inventory.Target(artifact.name, "EXECUTABLE", "", "", [],
                                             artifacts=[str(artifact)]),
        }, str(self.root), str(self.build))
        path = "tools/scripts/unread.py"
        entries = [inventory.CTestEntry("unrelated test", [str(artifact)], {})]
        families = [{"name": "scripts", "paths": [path], "build_targets": [artifact.name]}]
        plan = inventory.project_affected(model, [path], [], {}, entries, 1.0, families=families)
        self.assertEqual((plan.mode, plan.targets, plan.tests), ("focused", [], []))

    def test_mixed_plan_runs_source_test_and_names_deferred_tests(self) -> None:
        marker = self.root / "source-ran"
        script = self.root / "reader.py"
        script.write_text(f"from pathlib import Path\nPath({str(marker)!r}).touch()\n", encoding="utf-8")
        artifact = self.build / "compiled-target"
        model = inventory.CodeModel({
            artifact.name: inventory.Target(artifact.name, "EXECUTABLE", "", "", [],
                                             artifacts=[str(artifact)]),
        }, str(self.root), str(self.build))
        (self.build / "CTestTestfile.cmake").write_text(
            f'add_test([=[source test]=] "{sys.executable}" "-I" "{script.name}")\n'
            f'set_tests_properties([=[source test]=] PROPERTIES WORKING_DIRECTORY "{self.root}")\n'
            f'add_test([=[compiled test]=] "{artifact}")\n', encoding="utf-8")
        path = "tools/scripts/input.py"
        families = [{"name": "checks", "paths": [path],
                     "tests": ["compiled test", "source test"]}]
        error = io.StringIO()
        with (patch.object(affected_targets, "policy_families", return_value=families),
              patch("pr_head_affected_tests.diff_paths", return_value=[path]),
              patch.object(inventory, "codemodel_reply_available", return_value=True),
              patch.object(inventory, "load_codemodel_targets", return_value=model),
              patch.object(inventory, "changed_files", return_value=([path], [], None)),
              patch.object(inventory, "_test_cmake_texts", return_value={}),
              contextlib.redirect_stderr(error)):
            self.assertEqual(gate.main(["--root", str(self.root)]), 78)
        self.assertTrue(marker.is_file())
        self.assertIn("NEEDS_COMPILED_TARGETS (78)", error.getvalue())
        self.assertIn("tests: compiled test", error.getvalue())
        self.assertIn("targets: compiled-target", error.getvalue())

    def test_compiled_only_requirement_refuses_gate_tree(self) -> None:
        artifact = self.build / "required"
        model = inventory.CodeModel({
            artifact.name: inventory.Target(artifact.name, "EXECUTABLE", "", "", [],
                                             artifacts=[str(artifact)]),
        }, str(self.root), str(self.build))
        path = "tools/scripts/check.py"
        plan = inventory.project_affected(
            model, [path], [], {},
            [inventory.CTestEntry("required test", [str(artifact), str(self.root / path)], {})],
            1.0,
        )
        output = io.StringIO()
        with (patch.object(inventory, "project_working_diff", return_value=plan),
              patch.object(gate.subprocess, "run") as process,
              contextlib.redirect_stderr(output)):
            self.assertEqual(gate.main(["--root", str(self.root)]), 78)
        process.assert_not_called()
        self.assertIn("NEEDS_COMPILED_TARGETS (78): tests: required test; targets: required",
                      output.getvalue())

    def test_policy_selected_sdk_consumer_builds_declared_install_target(self) -> None:
        target = "pulp-sdk-install-dependencies"
        name = "cmake-rt-allocation-probe-sdk-consumer"
        path = "tools/scripts/input.py"
        model = inventory.CodeModel({target: inventory.Target(target, "UTILITY", "", "", [])},
                                    str(self.root), str(self.build))
        properties = {inventory.SELECT_WITH_TARGETS_PROPERTY: target}
        command = ["cmake", "-P", str(self.root / "test_sdk_consumer.cmake")]
        families = [{"name": "checks", "paths": [path], "tests": [name]}]
        for declaration, required in ((properties, [target]), ({}, [])):
            with self.subTest(declaration=declaration):
                entry = inventory.CTestEntry(name, command, declaration)
                plan = inventory.project_affected(
                    model, [path], [], {}, [entry], 1.0, families=families)
                self.assertEqual(plan.tests, [name])
                self.assertEqual(plan.targets, required)
                self.assertEqual(plan.source_tests, [] if required else [name])

    def test_source_only_plan_returns_the_script_result(self) -> None:
        script = self.root / "failure.py"
        script.write_text("raise SystemExit(1)\n", encoding="utf-8")
        plan = inventory.project_affected(
            inventory.CodeModel({}, str(self.root), str(self.build)), [script.name], [], {},
            [inventory.CTestEntry("source failure", [sys.executable, str(script)], {})], 1.0,
        )
        (self.build / "CTestTestfile.cmake").write_text(
            f'add_test([=[source failure]=] "{sys.executable}" "{script}")\n', encoding="utf-8")
        reports = self.build / "prepush-affected-junit"
        reports.mkdir()
        (reports / "batch-9.xml").write_text("from an earlier run", encoding="utf-8")
        error = io.StringIO()
        with (patch.object(inventory, "project_working_diff", return_value=plan),
              contextlib.redirect_stderr(error)):
            self.assertEqual(gate.main(["--root", str(self.root)]), 1)
        self.assertIn("prepush-affected-tests: FAILED: source failure\n", error.getvalue())
        self.assertIn(f"1 of 1 test(s) did not pass; CTest reports: {reports}\n", error.getvalue())
        self.assertEqual([path.name for path in reports.glob("*.xml")], ["batch-0.xml"])

    def test_every_test_that_did_not_pass_is_named_with_its_reason(self) -> None:
        results = {"passed": ["ok"], "failed": ["bad"], "skipped": ["late"], "notrun": ["self"],
                   "excluded_or_absent": ["gone"], "unbuilt": {"stale": "bin/tool"}}
        tests = ["ok", "bad", "late", "self", "gone", "stale", "lost"]
        error = io.StringIO()
        with (patch.object(gate.runner, "run_budgeted", return_value=results),
              contextlib.redirect_stderr(error)):
            self.assertEqual(gate.run_tests(self.build, tests, 1.0, 1), 1)
        lines = [line.removeprefix("prepush-affected-tests: ") for line in error.getvalue().splitlines()]
        self.assertEqual(lines[:-1], [
            "FAILED: bad", "NOT IN THE CTEST REPORT: gone", "NOT RUN (time budget): late",
            "NO RESULT: lost", "SKIPPED BY THE TEST: self", "UNBUILT PREREQUISITE: stale"])
        self.assertTrue(lines[-1].startswith("6 of 7 test(s) did not pass; "))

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
        self.assertEqual(plan.targets, [])
        with (patch.object(gate, "find_build", return_value=self.build),
              patch.object(inventory, "project_working_diff", return_value=plan),
              patch.object(gate, "run_tests", return_value=0, create=True) as run,
              patch.object(gate.subprocess, "run") as process):
            self.assertEqual(gate.main(["--root", str(self.root)]), 0)
        run.assert_called_once_with(self.build, ["check", "setup"], 600.0, 4)
        process.assert_not_called()

        entries.append(inventory.CTestEntry(
            "cleanup", [str(artifact)], {"FIXTURES_CLEANUP": ["data"]},
        ))
        compiled = inventory.project_affected(model, [path], [], {}, entries, 1.0, families=families)
        self.assertEqual(compiled.test_targets, ["irrelevant"])
        self.assertEqual(compiled.tests, ["check", "cleanup", "setup"])
        self.assertEqual(compiled.target_sources, ["fixture"])
        self.assertEqual(compiled.source_tests, ["setup"])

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

    def test_the_whole_suite_runner_is_told_to_report_unbuilt_prerequisites_as_not_checked(self) -> None:
        plan = SimpleNamespace(mode="all", tests=[], source_tests=[], targets=[], target_sources=[])
        seen: list[list[str]] = []

        def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
            seen.append(command)
            return subprocess.CompletedProcess(command, 77, "", "")

        with (patch.object(affected_targets, "policy_families", return_value=[]),
              patch.object(inventory, "project_working_diff", return_value=plan),
              patch.object(gate.subprocess, "run", side_effect=run),
              contextlib.redirect_stderr(io.StringIO())):
            self.assertEqual(gate.main(["--root", str(self.root)]), 77)
        self.assertIn("pr_head_affected_tests.py", seen[-1][1])
        self.assertIn("--unbuilt-not-checked", seen[-1])

    def run_extra_test(self, *, declared: bool, built: bool,
                       fixture: bool = False, slow: bool = False,
                       broken_install: bool = False) -> tuple[str, dict]:
        name = "consumer"
        archive = self.build / "libfixture.a"
        daemon = self.build / "fixture-daemon"
        daemon.touch()
        if built:
            archive.touch()
        marker = self.build / "consumer-ran"
        script = self.root / "consumer.py"
        body = f"from pathlib import Path\nPath({str(marker)!r}).touch()\n"
        if declared:
            install_input = archive.with_name("wrong-name.a") if broken_install else archive
            (self.build / "cmake_install.cmake").write_text(
                f'file(INSTALL DESTINATION "${{CMAKE_INSTALL_PREFIX}}/lib" '
                f'TYPE STATIC_LIBRARY FILES "{install_input}")\n', encoding="utf-8",
            )
            install = ["cmake", "--install", str(self.build), "--prefix", str(self.build / "sdk")]
            body += f"import subprocess\nsubprocess.run({install!r}, check=True)\n"
        script.write_text(body, encoding="utf-8")
        registration = f'add_test({name} "{sys.executable}" "{script}")\n'
        if slow:
            registration += f'set_tests_properties({name} PROPERTIES LABELS "slow-affected")\n'
        prerequisite_test = name
        if fixture:
            prerequisite_test = "setup"
            registration += (
                f'add_test(setup "{sys.executable}" "{script}")\n'
                f'set_tests_properties({name} PROPERTIES FIXTURES_REQUIRED "sdk")\n'
                'set_tests_properties(setup PROPERTIES FIXTURES_SETUP "sdk")\n'
            )
        if declared:
            registration += (
                f'set_tests_properties({prerequisite_test} PROPERTIES '
                'PULP_SELECT_WITH_TARGETS "sdk-install;daemon")\n'
            )
        (self.build / "CTestTestfile.cmake").write_text(registration, encoding="utf-8")
        model = inventory.CodeModel({
            "sdk-install": inventory.Target("sdk-install", "UTILITY", "", "", [],
                                            dependencies=["fixture"]),
            "fixture": inventory.Target("fixture", "STATIC_LIBRARY", "", "", [],
                                         artifacts=[str(archive)]),
            "daemon": inventory.Target("daemon", "EXECUTABLE", "", "", [],
                                        artifacts=[str(daemon)]),
        }, str(self.root), str(self.build))
        selection = SimpleNamespace(mode="all", tests=[], source_tests=[], targets=[], target_sources=[])
        plan = {"tests": [name], "mode": "all", "reason": "build system changed",
                "families": {}, "changed": [], "required_input_tests": [name],
                "required_family_tests": [name], "merge_only": [name]}
        summary = self.build / "summary.json"
        run = subprocess.run

        def dispatch(command: list[str], **kwargs: object) -> subprocess.CompletedProcess:
            if len(command) > 1 and Path(command[1]).name == "pr_head_affected_tests.py":
                code = gate.runner.main(command[2:] + [
                    "--label-exclude", "gui", "--junit-dir", str(self.build),
                    "--summary-json", str(summary),
                ])
                return subprocess.CompletedProcess(command, code)
            return run(command, **kwargs)

        output = io.StringIO()
        with (patch.object(affected_targets, "policy_families", return_value=[]),
              patch.object(inventory, "project_working_diff", return_value=selection),
              patch.object(inventory, "load_codemodel_targets", return_value=model),
              patch.object(gate.runner, "diff_paths", return_value=[]),
              patch.object(gate.runner, "select", return_value=plan),
              patch.object(gate.runner, "label_base_failures", return_value={}),
              patch.object(gate.subprocess, "run", side_effect=dispatch),
              contextlib.redirect_stdout(output), contextlib.redirect_stderr(output)):
            self.assertEqual(gate.main(["--root", str(self.root)]), int(broken_install),
                             output.getvalue())
        result = json.loads(summary.read_text(encoding="utf-8"))
        self.assertEqual(marker.is_file(), result["passed"] + result["failed"] == 1)
        return output.getvalue(), result

    def test_extra_test_with_unbuilt_targets_is_not_checked(self) -> None:
        output, result = self.run_extra_test(declared=True, built=False)
        self.assertIn("NOT CHECKED locally: consumer (needs targets sdk-install built; CI runs it)",
                      output)
        self.assertEqual((result["passed"], result["failed"], result["unbuilt_not_checked"]),
                         (0, 0, 1))

    def test_slow_affected_install_with_unbuilt_targets_is_not_checked(self) -> None:
        output, result = self.run_extra_test(declared=True, built=False, slow=True)
        self.assertIn("NOT CHECKED locally: consumer (needs targets sdk-install built; CI runs it)",
                      output)
        self.assertEqual((result["passed"], result["failed"], result["unbuilt_not_checked"]),
                         (0, 0, 1))

    def test_installed_sdk_test_declares_full_install_prerequisite(self) -> None:
        quality = (ROOT / "test/cmake/quality_tests.cmake").read_text(encoding="utf-8")
        registration = quality.split("add_test(NAME agent-capability-installed-sdk", 1)[1]
        properties = registration.split("unset(_pulp_agent_capability_installed_args)", 1)[0]
        self.assertIn('PULP_SELECT_WITH_TARGETS "pulp-sdk-install-dependencies"', properties)

    def test_extra_test_with_built_targets_runs(self) -> None:
        output, result = self.run_extra_test(declared=True, built=True)
        self.assertNotIn("NOT CHECKED locally: consumer", output)
        self.assertEqual(result["passed_tests"], ["consumer"])

    def test_extra_test_with_built_targets_still_reports_a_real_failure(self) -> None:
        _, result = self.run_extra_test(declared=True, built=True, slow=True, broken_install=True)
        log = (self.build / "Testing/Temporary/LastTest.log").read_text(encoding="utf-8")
        self.assertIn("file INSTALL cannot find", log)
        self.assertIn("wrong-name.a", log)
        self.assertEqual(result["failed_tests"], ["consumer"])
        self.assertEqual(result["unbuilt_not_checked"], 0)

    def test_extra_test_without_declared_targets_runs(self) -> None:
        output, result = self.run_extra_test(declared=False, built=False)
        self.assertNotIn("NOT CHECKED locally: consumer", output)
        self.assertEqual(result["passed_tests"], ["consumer"])

    def test_extra_test_cannot_pull_in_an_unbuilt_fixture(self) -> None:
        output, result = self.run_extra_test(declared=True, built=False, fixture=True)
        self.assertIn("NOT CHECKED locally: consumer (needs targets sdk-install built; CI runs it)",
                      output)
        self.assertEqual((result["passed"], result["failed"], result["unbuilt_not_checked"]),
                         (0, 0, 1))

    def test_aggregate_target_uses_generated_ninja_inputs(self) -> None:
        queries = {
            "sdk-install": "sdk-install:\n  input: phony\n    libfixture.a\n    missing-everest.a\n  outputs:\n",
            "libfixture.a": "libfixture.a:\n  input: CXX_STATIC_LIBRARY_LINKER\n    fixture.o\n  outputs:\n",
            "missing-everest.a": "missing-everest.a:\n  input: C_STATIC_LIBRARY_LINKER\n    everest.o\n  outputs:\n",
        }

        def reply(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess(command, 0, queries[command[-1]], "")

        with patch.object(gate.subprocess, "run", side_effect=reply) as run:
            self.assertEqual(
                gate.runner.ninja_target_outputs(self.build, "sdk-install"),
                {(self.build / "libfixture.a").resolve(),
                 (self.build / "missing-everest.a").resolve()},
            )
        self.assertEqual(run.call_args.kwargs.get("encoding"), "utf-8")

    def test_aggregate_target_walks_nested_ninja_prerequisites(self) -> None:
        queries = {
            "sdk-install": "sdk-install:\n  input: phony\n    install-sdk\n  outputs:\n",
            "install-sdk": "install-sdk:\n  input: phony\n    _deps/mbedtls-build/3rdparty/everest/libeverest.a\n  outputs:\n",
            "_deps/mbedtls-build/3rdparty/everest/libeverest.a": "libeverest.a:\n  input: C_LINKER\n    everest.o\n  outputs:\n",
        }

        def run(command: list[str], **kwargs: object) -> subprocess.CompletedProcess:
            target = command[-1]
            return subprocess.CompletedProcess(command, 0, queries[target], "")

        with patch.object(gate.subprocess, "run", side_effect=run):
            self.assertEqual(
                gate.runner.ninja_target_outputs(self.build, "sdk-install"),
                {(self.build / "_deps/mbedtls-build/3rdparty/everest/libeverest.a").resolve()},
            )

    @unittest.skipUnless(os.name == "posix", "requires an executable shell fixture")
    def test_cookbook_refusal_defers_only_when_cli_is_unbuilt(self) -> None:
        name = "graph-named-bus-cookbook-notation-refusal"
        cli = self.build / "tools" / "cli" / "pulp-cpp"
        registration = ROOT / "test/cmake/g11_cookbook_tests.cmake"
        validator = ROOT / "test/cmake/g11_notation_refusal.cmake"
        (self.root / "cmake").mkdir()
        (self.root / "cmake" / validator.name).symlink_to(validator)
        (self.root / "cli.c").write_text("int main(void) { return 0; }\n", encoding="utf-8")
        (self.root / "CMakeLists.txt").write_text(
            f'''cmake_minimum_required(VERSION 3.24)
project(cookbook_refusal C)
enable_testing()
set(PULP_ENABLE_GPU ON)
add_executable(pulp-cli cli.c)
set_target_properties(pulp-cli PROPERTIES OUTPUT_NAME pulp-cpp
    RUNTIME_OUTPUT_DIRECTORY "{cli.parent.as_posix()}")
include("{registration.as_posix()}")
''',
            encoding="utf-8",
        )
        subprocess.run(["cmake", "-S", str(self.root), "-B", str(self.build), "-G", "Ninja"],
                       check=True, capture_output=True, encoding="utf-8")

        self.assertEqual(gate.runner.tests_needing_targets(self.build, [name]),
                         {name: {"pulp-cli"}})
        missing = subprocess.run(
            ["ctest", "--test-dir", str(self.build), "-LE", "gui", "-R", f"^{name}$",
             "--output-on-failure"],
            capture_output=True, encoding="utf-8", check=False,
        )
        self.assertIn("***Not Run", missing.stdout)
        self.assertIn("Unable to find required file:", missing.stdout + missing.stderr)

        cli.parent.mkdir(parents=True, exist_ok=True)
        cli.write_text("#!/bin/sh\necho 'wrong refusal' >&2\nexit 2\n", encoding="utf-8")
        cli.chmod(0o755)
        self.assertEqual(gate.runner.tests_needing_targets(self.build, [name]), {})
        results = gate.runner.run_budgeted(
            self.build, [name], budget=20, jobs=1, label_exclude="gui",
            junit_dir=self.build, chunk=1, declared_artifacts=frozenset({str(cli)}),
        )
        self.assertEqual(results["failed"], [name])
        self.assertEqual(results["unbuilt"], {})
        self.assertIn("expected refusal exit 1, got 2",
                      gate.runner.junit_case_outputs(self.build / "batch-0.xml")[name])

    def test_direct_cli_script_checks_declare_the_cli_prerequisite(self) -> None:
        cmake = (ROOT / "tools/cli/CMakeLists.txt").read_text(encoding="utf-8")
        grouped = cmake.split("set_tests_properties(\n        cli-help", 1)[1].split(
            "PROPERTIES\n        PULP_SELECT_WITH_TARGETS", 1)[0]
        for name in (
                "cli-forge-catalog-json", "cli-forge-help", "cli-doctor",
                "cli-status", "cli-cache-status", "cli-dsp-help",
                "cli-minos-help", "cli-minos-measure-self", "cli-projects-help",
                "cli-doctor-caches-json", "cli-no-new-alias"):
            with self.subTest(name=name):
                self.assertIn(name, grouped)
        catalog = cmake.split("set_tests_properties(cli-forge-catalog-check PROPERTIES", 1)[1]
        self.assertIn('PULP_SELECT_WITH_TARGETS "pulp-cli"', catalog)
        self.assertIn('REQUIRED_FILES "$<TARGET_FILE:pulp-cli>"', catalog)
    def test_a_subdirectory_custom_target_resolves_to_its_real_outputs(self) -> None:
        # The shape Ninja prints for add_custom_target(cli DEPENDS tool) in tools/:
        # every alias is phony, and the staged tool has neither a slash nor a suffix.
        queries = {
            "cli": "cli:\n  input: phony\n    tools/cli\n  outputs:\n",
            "tools/cli": "tools/cli:\n  input: phony\n    tools/CMakeFiles/cli\n    | tool\n  outputs:\n    cli\n",
            "tools/CMakeFiles/cli": "tools/CMakeFiles/cli:\n  input: phony\n    tool\n  outputs:\n    tools/cli\n",
            "tool": "tool:\n  input: CUSTOM_COMMAND\n    /src/Cargo.toml\n  outputs:\n    tools/cli\n",
        }

        def run(command: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess(command, 0, queries[command[-1]], "")

        tool = (self.build / "tool").resolve()
        self.assertFalse(tool.exists())
        with patch.object(gate.subprocess, "run", side_effect=run):
            self.assertEqual(gate.runner.ninja_target_outputs(self.build, "cli"), {tool})
            # A target built at the top of the tree is its own output.
            self.assertEqual(gate.runner.ninja_target_outputs(self.build, "tool"), {tool})
            tool.write_text("built", encoding="utf-8")
            self.assertEqual(gate.runner.ninja_target_outputs(self.build, "cli"), {tool})

    def test_extra_test_defers_an_unbuilt_aggregate_prerequisite(self) -> None:
        entry = inventory.CTestEntry(
            "consumer", [],
            {inventory.SELECT_WITH_TARGETS_PROPERTY: "sdk-install"},
        )
        model = inventory.CodeModel(
            {"sdk-install": inventory.Target("sdk-install", "UTILITY", "", "", [])},
            str(self.root), str(self.build),
        )
        missing = (self.build / "libeverest.a").resolve()
        with (patch.object(inventory, "load_projection_ctest_entries", return_value=[entry]),
              patch.object(inventory, "load_codemodel_targets", return_value=model),
              patch.object(gate.runner, "ninja_target_outputs", return_value={missing})):
            self.assertEqual(
                gate.runner.tests_needing_targets(self.build, ["consumer"]),
                {"consumer": {"sdk-install"}},
            )


if __name__ == "__main__":
    unittest.main()
