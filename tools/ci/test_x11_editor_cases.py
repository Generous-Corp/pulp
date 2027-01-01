#!/usr/bin/env python3
"""Selftest for x11_editor_cases.py: a case that did not run is never a pass."""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import x11_editor_cases as gate  # noqa: E402

WORKFLOW = ".github/workflows/x11-editor-gate.yml"


def report(statuses: dict[str, str]) -> str:
    inner = {"run": "", "fail": "<failure/>", "notrun": "<skipped/>", "disabled": ""}
    rows = "".join(f'<testcase name="{name}" status="{status}">{inner[status]}</testcase>'
                   for name, status in statuses.items())
    return f"<testsuite>{rows}</testsuite>"


class Results(unittest.TestCase):
    def test_all_cases_run_and_pass(self) -> None:
        self.assertEqual(gate.problems(report(dict.fromkeys(gate.CASES, "run"))), [])

    def test_each_other_outcome_of_each_case_is_reported(self) -> None:
        for name in gate.CASES:
            for status in ("fail", "notrun", "disabled"):
                with self.subTest(name=name, status=status):
                    found = gate.problems(report({**dict.fromkeys(gate.CASES, "run"), name: status}))
                    self.assertEqual(len(found), 1)
                    self.assertIn(name, found[0])

    def test_a_case_without_a_result_is_reported(self) -> None:
        for name in gate.CASES:
            with self.subTest(name=name):
                rest = {case: "run" for case in gate.CASES if case != name}
                self.assertEqual(gate.problems(report(rest)), [f"{name}: 0 results, expected 1"])

    def test_an_unbuilt_target_misses_every_case(self) -> None:
        self.assertEqual(gate.missing_cases({f"{gate.TARGET}_NOT_BUILT"}), list(gate.CASES))
        self.assertEqual(gate.missing_cases(set(gate.CASES)), [])

    def test_runner_requires_fresh_complete_successful_ctest_output(self) -> None:
        for outcome in ("pass", "unregistered", "missing", "stale", "skipped", "failed", "exit"):
            with self.subTest(outcome=outcome), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                stale = root / "x11-editor.junit.xml"
                if outcome == "stale":
                    stale.write_text(report(dict.fromkeys(gate.CASES, "run")), encoding="utf-8")
                def ctest(args, **kwargs):
                    if "--show-only=json-v1" in args:
                        names = [] if outcome == "unregistered" else gate.CASES
                        import json
                        return subprocess.CompletedProcess(args, 0, json.dumps({"tests": [{"name": n} for n in names]}))
                    statuses = dict.fromkeys(gate.CASES, "run")
                    if outcome in ("skipped", "failed"):
                        statuses[gate.CASES[0]] = "notrun" if outcome == "skipped" else "fail"
                    if outcome not in ("missing", "stale"):
                        Path(args[args.index("--output-junit") + 1]).write_text(report(statuses), encoding="utf-8")
                    return subprocess.CompletedProcess(args, 1 if outcome == "exit" else 0)
                with mock.patch.object(gate.subprocess, "run", side_effect=ctest):
                    self.assertEqual(gate.run(root), 0 if outcome == "pass" else 1)

    def test_report_symlink_never_changes_its_destination(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            victim = root / "victim"
            victim.write_text("keep", encoding="utf-8")
            build = root / "build"
            build.mkdir()
            try:
                (build / "x11-editor.junit.xml").symlink_to(victim)
            except OSError as exc:
                self.skipTest(f"cannot create a symlink: {exc}")
            def ctest(args, **kwargs):
                if "--show-only=json-v1" in args:
                    import json
                    return subprocess.CompletedProcess(args, 0, json.dumps({"tests": [{"name": n} for n in gate.CASES]}))
                Path(args[args.index("--output-junit") + 1]).write_text(report(dict.fromkeys(gate.CASES, "run")), encoding="utf-8")
                return subprocess.CompletedProcess(args, 0)
            with mock.patch.object(gate.subprocess, "run", side_effect=ctest):
                gate.run(build)
            self.assertEqual(victim.read_text(encoding="utf-8"), "keep")

    def test_changed_paths_preserve_quoted_unicode_and_rename_sides(self) -> None:
        names = ["unicode-é"]
        if os.name != "nt":
            names.append('a "quote" é')
        for filename in names:
            with self.subTest(filename=filename), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                def git(*args):
                    return subprocess.run(["git", "-C", tmp, *args], check=True, capture_output=True)
                git("init", "-q")
                git("config", "user.email", "test@example.invalid")
                git("config", "user.name", "Test")
                git("config", "core.quotePath", "true")
                (root / "core").mkdir()
                (root / "core" / filename).write_text("same", encoding="utf-8")
                git("add", ".")
                git("commit", "-qm", "base")
                git("branch", "base")
                (root / "core" / filename).rename(root / "outside")
                git("add", "-A")
                git("commit", "-qm", "rename")
                with mock.patch.object(gate, "REPO", root):
                    paths = gate.changed_paths("base")
                self.assertEqual(set(paths), {f"core/{filename}", "outside"})
                self.assertTrue(gate.is_relevant(paths))


class Contract(unittest.TestCase):
    def test_the_names_are_those_of_the_source(self) -> None:
        source = (gate.REPO / gate.TEST_SOURCE).read_text(encoding="utf-8")
        self.assertEqual(re.findall(r'^TEST_CASE\("([^"]+)"', source, re.M), list(gate.CASES))
        # Any other way to declare a case would escape the line above.
        declared = re.findall(r"\b(?:TEST_CASE|SCENARIO|METHOD_AS_TEST_CASE)\w*\s*\(", source)
        self.assertEqual(len(declared), len(gate.CASES))

    def test_editor_target_needs_both_formats_and_xtst(self) -> None:
        # Configure the production registration without compiling or probing the
        # host. OFF prevents find_library and find_path from searching locally.
        module = "integrations/pulp-vellum/tests/x11_editor_tests.cmake"
        registration = gate.REPO / "integrations/pulp-vellum/tests/CMakeLists.txt"
        self.assertIn("/x11_editor_tests.cmake)", registration.read_text(encoding="utf-8"))
        fixture = """
cmake_minimum_required(VERSION 3.24)
project(EditorRegistration NONE)
# No toolchain is needed to check target registration. Never build this fixture.
set(CMAKE_CXX_LINK_EXECUTABLE "${CMAKE_COMMAND} -E false")
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}")
foreach(dep IN ITEMS pulp-vellum-scripted Catch2::Catch2WithMain pulp::format-clap-core vst3-sdk)
    if(NOT dep STREQUAL MISSING)
        add_library(${dep} INTERFACE IMPORTED)
    endif()
endforeach()
set(PULP_X11_XTEST_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(PULP_X11_XTEST_LIBRARY Xtst)
set(PULP_XVFB_RUN "${CMAKE_COMMAND}")
if(MISSING STREQUAL "PULP_XVFB_RUN")
    set(PULP_XVFB_RUN OFF)
endif()
if(MISSING MATCHES "^PULP_X11_")
    set(${MISSING} OFF)
endif()
include("${MODULE}")
if(TARGET pulp-test-editor-formats-x11)
    if(MISSING)
        message(FATAL_ERROR "Registered despite missing ${MISSING}")
    endif()
    get_property(emulator TARGET pulp-test-editor-formats-x11 PROPERTY CROSSCOMPILING_EMULATOR)
    if(NOT emulator STREQUAL "${PULP_XVFB_RUN};-a;${CMAKE_COMMAND};-E;env;PULP_X11_TEST_ALLOW_INPUT=1")
        message(FATAL_ERROR "Editor tests are not isolated: ${emulator}")
    endif()
    set_property(TARGET pulp-test-editor-formats-x11 PROPERTY LINKER_LANGUAGE CXX)
elseif(NOT MISSING)
    message(FATAL_ERROR "No editor target with all dependencies present")
endif()
"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "CMakeLists.txt").write_text(fixture, encoding="utf-8")
            (root / "Catch.cmake").write_text("function(catch_discover_tests)\nendfunction()\n", encoding="utf-8")
            for i, missing in enumerate(("", "vst3-sdk", "pulp::format-clap-core", "PULP_X11_XTEST_LIBRARY",
                                         "PULP_X11_XTEST_INCLUDE_DIR", "PULP_XVFB_RUN")):
                with self.subTest(missing=missing):
                    result = subprocess.run(
                        ["cmake", "-S", tmp, "-B", str(root / str(i)), f"-DMODULE={gate.REPO / module}",
                         f"-DPULP_ROOT_DIR={gate.REPO}", f"-DMISSING={missing}"],
                        capture_output=True, text=True, encoding="utf-8", timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_paths(self) -> None:
        for path in ("pulp.lock", "core/format/src/clap_contract_gui.cpp", gate.TEST_SOURCE, WORKFLOW,
                     "tools/ci/checkout_location_guard.py", "tools/ci/build_dir_lock.py",
                     "integrations/pulp-vellum/include/pulp/vellum/editor.hpp"):
            with self.subTest(path=path):
                self.assertTrue(gate.is_relevant([path]), path)
                self.assertTrue((gate.REPO / path).exists(), path)
        self.assertFalse(gate.is_relevant(["docs/guides/local-ci.md", "README.md", "test/test_view.cpp"]))
        self.assertFalse(gate.is_relevant([]))

    def test_the_workflow_runs_on_every_pull_request_and_push_to_main(self) -> None:
        text = (gate.REPO / WORKFLOW).read_text(encoding="utf-8")
        triggers = text.split("\non:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertIn("  pull_request:\n", triggers)
        self.assertIn("  push:\n    branches: [main]\n", triggers)
        self.assertNotIn("paths", triggers)
        # The scope step skips only against a pull request's base, so main runs every case.
        self.assertIn("BASE_SHA: ${{ github.event.pull_request.base.sha }}\n", text)
        self.assertIn("cancel-in-progress: ${{ github.event_name == 'pull_request' }}\n", text)
        self.assertNotIn("continue-on-error", text)
        # Only the scope step's answer may skip a step, and it skips all that follow.
        steps = text.split("        id: scope\n", 1)[1].split("\n  offgate-report:\n", 1)[0]
        self.assertEqual(re.findall(r"^        if: (.*)$", text.split("\n  offgate-report:\n", 1)[0], re.M),
                         ["steps.scope.outputs.relevant == 'true'"] * steps.count("\n      - name: "))
        for leg in ("{arch: x64, runner: ubuntu-24.04}", "{arch: arm64, runner: ubuntu-24.04-arm}"):
            self.assertIn(f"- {leg}\n", text)
        self.assertIn(f"--target {gate.TARGET}\n", text)
        self.assertIn("x11_editor_cases.py run", text)

    def test_a_red_main_run_is_reported(self) -> None:
        report = (gate.REPO / WORKFLOW).read_text(encoding="utf-8").split("\n  offgate-report:\n", 1)[1]
        self.assertIn("needs: [x11-editor]\n", report)
        self.assertIn("report_issue: ${{ github.event_name == 'push' && ", report)
        self.assertIn("platform: linux\n", report)
        self.assertIn("conclusion: ${{ needs.x11-editor.result }}\n", report)


if __name__ == "__main__":
    unittest.main()
