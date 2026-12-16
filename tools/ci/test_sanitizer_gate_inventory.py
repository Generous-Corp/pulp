#!/usr/bin/env python3
"""The sanitizer lanes never run a gate-inventory check.

A gate-inventory check compares a manifest generated from the gate configure
(test/ctest_script_inputs/, the changed-surface families, the consumption
census, the source-selftest lane) against the configured build's own ctest
inventory. A sanitizer configure registers a different set of tests by design
(GPU off, other options), so there the check reports drift that is not drift.

This keeps two halves in step:
- every test registered as `<checker> --build-dir ${CMAKE_BINARY_DIR}` with a
  bare `--check`/`check` verb carries the `gate-inventory` label, and every
  labelled test is such a check;
- every ctest run in .github/workflows/sanitizers.yml either excludes that
  label or selects tests by a pattern none of those checks matches.

A new drift check registered the same way is caught here until it is labelled.
"""

from __future__ import annotations

import json
import re
import subprocess
import shlex
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
WORKFLOW = REPO / ".github" / "workflows" / "sanitizers.yml"
LABEL = "gate-inventory"

ADD_TEST = re.compile(r"add_test\(\s*NAME\s+([\w.\-]+)\s+COMMAND\b(.*?)\)\s*$", re.S | re.M)
LABELLED = re.compile(
    r"set_property\(\s*TEST\s+([\w.\-]+)\s+APPEND\s+PROPERTY\s+LABELS\s+([^)]*)\)", re.S)


def cmake_texts(repo: Path = REPO) -> dict[str, str]:
    paths = sorted((repo / "test" / "cmake").glob("*.cmake")) + [repo / "CMakeLists.txt"]
    return {str(p.relative_to(repo)): p.read_text(encoding="utf-8") for p in paths}


def gate_inventory_checks(texts: dict[str, str]) -> set[str]:
    """Tests that check a committed manifest against the configured build."""
    found = set()
    for text in texts.values():
        for name, body in ADD_TEST.findall(text):
            tokens = body.split()
            build_dir = any(
                t == "--build-dir" and "CMAKE_BINARY_DIR" in tokens[i + 1]
                for i, t in enumerate(tokens[:-1]))
            verb = any(t.strip('"') in ("--check", "check") for t in tokens)
            if build_dir and verb:
                found.add(name)
    return found


def labelled(texts: dict[str, str]) -> set[str]:
    return {name for text in texts.values()
            for name, labels in LABELLED.findall(text) if LABEL in labels.split()}


def ctest_commands(workflow: str) -> list[str]:
    """Each `ctest --test-dir ...` invocation, continuation lines joined."""
    commands, current = [], None
    for raw in workflow.splitlines():
        line = raw.split("  #", 1)[0].strip()
        if current is None and line.startswith("ctest --test-dir"):
            current = ""
        if current is None:
            continue
        current += " " + line.rstrip("\\").strip()
        if not line.endswith("\\"):
            commands.append(current.strip())
            current = None
    return commands


def sanitizer_problems(workflow: str, members: set[str]) -> list[str]:
    problems = []
    commands = ctest_commands(workflow)
    if not commands:
        return ["no ctest invocation found in the sanitizer workflow"]
    for command in commands:
        args = shlex.split(command)
        value = {flag: args[i + 1] for i, flag in enumerate(args[:-1])
                 if flag in ("--label-exclude", "-LE", "--tests-regex", "-R", "-L")}
        exclude = value.get("--label-exclude") or value.get("-LE")
        if exclude is not None:
            if LABEL not in exclude.split("|"):
                problems.append(f"{command[:60]}...: --label-exclude lacks {LABEL}")
            continue
        pattern = value.get("--tests-regex") or value.get("-R")
        if pattern is not None:
            hits = sorted(m for m in members if re.search(pattern, m))
            if hits:
                problems.append(f"{command[:60]}...: its selection includes {hits}")
            continue
        if value.get("-L") is None:
            problems.append(f"{command[:60]}...: runs every test without excluding {LABEL}")
    return problems


class GateInventoryLabelTests(unittest.TestCase):
    def test_every_gate_inventory_check_carries_the_label(self) -> None:
        texts = cmake_texts()
        self.assertEqual(sorted(gate_inventory_checks(texts)), sorted(labelled(texts)))

    def test_control_the_scan_finds_the_known_checks(self) -> None:
        # An empty scan would make the comparison above vacuous.
        known = {"script-test-inputs-drift", "changed-surface-script-families-drift",
                 "consumption-census-drift", "source-selftest-lane-contract"}
        self.assertLessEqual(known, gate_inventory_checks(cmake_texts()))

    def test_control_an_unlabelled_check_is_reported(self) -> None:
        texts = {"x.cmake": 'add_test(NAME new-drift COMMAND ${Python3_EXECUTABLE}\n'
                            '    tool.py --check --build-dir "${CMAKE_BINARY_DIR}")\n'}
        self.assertEqual(gate_inventory_checks(texts), {"new-drift"})
        self.assertEqual(labelled(texts), set())

    def test_control_a_diff_scoped_registration_check_is_not_a_member(self) -> None:
        texts = {"x.cmake": 'add_test(NAME reg COMMAND ${Python3_EXECUTABLE}\n'
                            '    tool.py --build-dir "${CMAKE_BINARY_DIR}" --check-diff-scoped)\n'}
        self.assertEqual(gate_inventory_checks(texts), set())


class SanitizerWorkflowTests(unittest.TestCase):
    def test_every_sanitizer_ctest_run_excludes_gate_inventory_checks(self) -> None:
        members = gate_inventory_checks(cmake_texts())
        self.assertEqual(
            sanitizer_problems(WORKFLOW.read_text(encoding="utf-8"), members), [])

    def test_control_the_workflow_has_broad_runs_to_check(self) -> None:
        commands = ctest_commands(WORKFLOW.read_text(encoding="utf-8"))
        self.assertGreaterEqual(sum("--label-exclude" in c for c in commands), 3)

    def test_control_a_run_without_the_label_is_reported(self) -> None:
        workflow = ("        run: |\n"
                    "          ctest --test-dir build-x --output-on-failure \\\n"
                    "            --label-exclude 'validation|slow'\n")
        self.assertEqual(len(sanitizer_problems(workflow, {"a-drift"})), 1)

    def test_control_a_regex_selecting_a_member_is_reported(self) -> None:
        workflow = "          ctest --test-dir build-x -j1 --tests-regex 'Timer|a-drift'\n"
        self.assertEqual(len(sanitizer_problems(workflow, {"a-drift"})), 1)
        workflow = "          ctest --test-dir build-x -j1 --tests-regex 'Timer'\n"
        self.assertEqual(sanitizer_problems(workflow, {"a-drift"}), [])

    def test_control_an_unfiltered_run_is_reported(self) -> None:
        workflow = "          ctest --test-dir build-x --output-on-failure\n"
        self.assertEqual(len(sanitizer_problems(workflow, {"a-drift"})), 1)


PYTHON_ONLY_SELFTESTS = ("deps-audit-vellum-drift-selftest", "clean-lane-builds-selftest",
                         "format-core-public-headers-ui-free-closure")

# Python and shell selftests that run no instrumented code and are left to the required
# lanes. The list is empty here: the guard below is the policy, and the names (with the
# matching sanitizers.yml exclusions) arrive in a later change that only adds data.
SCRIPT_ONLY_SELFTESTS: tuple[str, ...] = ()
# Of those, the ones that are source selftests: the macOS ctest run excludes the
# `source-selftest` label and the required context `Enforce version & skill sync`
# runs them instead. Every other listed name must run in the macOS gate's ctest.
SOURCE_LANE_SELFTESTS: frozenset[str] = frozenset()

BUILD_WORKFLOW = REPO / ".github" / "workflows" / "build.yml"


def exclude_regex(workflow: str, build_dir: str) -> str:
    """The --exclude-regex of the ctest run over `build_dir`."""
    found = []
    for command in ctest_commands(workflow):
        args = shlex.split(command)
        if build_dir in args and "--exclude-regex" in args:
            found.append(args[args.index("--exclude-regex") + 1])
    if len(found) != 1:
        raise AssertionError(f"expected one --exclude-regex run over {build_dir}, found {len(found)}")
    return found[0]


def selected(regex: str, name: str) -> bool:
    """Whether ctest --exclude-regex leaves `name` selected (ctest searches, not matches)."""
    return re.search(regex, name) is None


class AsanExcludeSelectionTests(unittest.TestCase):
    """The effective ASan selection: three Python-only selftests are out, nothing else moves."""

    def regex(self) -> str:
        return exclude_regex(WORKFLOW.read_text(encoding="utf-8"), "build-asan")

    def test_the_three_python_only_selftests_are_excluded(self) -> None:
        for name in PYTHON_ONLY_SELFTESTS:
            with self.subTest(name=name):
                self.assertFalse(selected(self.regex(), name))

    def test_control_the_previous_filter_selected_them(self) -> None:
        # The filter before the exclusion: the new regex without the three alternatives.
        old = "|".join(part for part in self.regex().split("|")
                        if part.strip("^$") not in PYTHON_ONLY_SELFTESTS)
        self.assertNotEqual(old, self.regex())
        for name in PYTHON_ONLY_SELFTESTS:
            with self.subTest(name=name):
                self.assertTrue(selected(old, name))

    def test_unaffected_tests_stay_selected(self) -> None:
        for name in ("pulp-test-au-plugin-state", "format-core-public-headers-ui-free-symbols",
                     "deps-audit-selftest"):
            with self.subTest(name=name):
                self.assertTrue(selected(self.regex(), name))

    def test_the_new_alternatives_match_whole_names_only(self) -> None:
        for name in PYTHON_ONLY_SELFTESTS:
            for lookalike in (f"{name}-extra", f"pre-{name}"):
                with self.subTest(lookalike=lookalike):
                    self.assertTrue(selected(self.regex(), lookalike))

    def test_control_a_run_with_no_exclude_regex_is_reported(self) -> None:
        with self.assertRaises(AssertionError):
            exclude_regex("          ctest --test-dir build-asan -L lifecycle\n", "build-asan")


def script_only_problems(workflow: str, names, other_workflows: dict[str, str], gate_args: str,
                         source: set[str], source_lane: set[str], cmake: str) -> list[str]:
    """Policy for script-only selftests: out of ASan/UBSan, never out of a required lane."""
    problems = []
    for build_dir in ("build-asan", "build-ubsan"):
        regex = exclude_regex(workflow, build_dir)
        for name in names:
            if selected(regex, name):
                problems.append(f"{build_dir} still selects {name}")
            for lookalike in (f"{name}-negative", f"pre-{name}"):
                if not selected(regex, lookalike):
                    problems.append(f"{build_dir} exclusion of {name} also drops {lookalike}")
    if any(name in exclude_regex(workflow, "build-tsan") for name in names):
        problems.append("the tsan lane selection changed")
    for wf, text in other_workflows.items():
        for name in names:
            if f"^{name}$" in text or re.search(rf"(?:exclude-regex|-E)\b[^\n]*{re.escape(name)}", text):
                problems.append(f"{wf} excludes {name}")
    match = re.search(r"label_exclude='([^']*)'", gate_args)
    if not match or "source-selftest" not in match.group(1).split("|"):
        problems.append("the gate does not exclude the source-selftest label")
        return problems
    excluded = set(match.group(1).split("|"))
    if {n for n in names if n in source} != set(source_lane):
        problems.append("the source-lane set does not match the source selftests listed")
    for name in names:
        registered = [m.group(1) for m in re.finditer(r"set_tests_properties\(([^)]*)\)", cmake, re.S)
                      if re.search(rf"(?:^|\s){re.escape(name)}(?:\s|$)", m.group(1))]
        if not (registered or re.search(rf"add_test\(\s*NAME\s+{re.escape(name)}\b", cmake)):
            problems.append(f"{name} is not registered under test/")
        if name in source:
            continue
        labels = {label for block in registered
                  for group in re.findall(r'LABELS\s+"([^"]*)"', block)
                  for label in group.split(";")}
        if labels & excluded:
            problems.append(f"{name} carries {sorted(labels & excluded)} and runs in no required lane")
    return problems


FIXTURE_NAMES = ("fx-script-a", "fx-script-b", "fx-source-c")
FIXTURE_ASAN = "^fx-script-a$|^fx-script-b$|^fx-source-c$"
FIXTURE_GATE = "label_exclude='slow|source-selftest'\n"
FIXTURE_CMAKE = ('add_test(NAME fx-script-a COMMAND true)\n'
                 'add_test(NAME fx-script-b COMMAND true)\n'
                 'set_tests_properties(fx-script-b PROPERTIES LABELS "unit")\n'
                 'add_test(NAME fx-source-c COMMAND true)\n')


def fixture_workflow(asan: str = FIXTURE_ASAN, ubsan: str = FIXTURE_ASAN, tsan: str = "other") -> str:
    def run(build_dir: str, regex: str) -> str:
        return (f"          ctest --test-dir {build_dir} --output-on-failure \\\n"
                f"            --exclude-regex '{regex}'\n")
    return run("build-asan", asan) + run("build-ubsan", ubsan) + run("build-tsan", tsan)


def fixture_problems(**override) -> list[str]:
    args = dict(workflow=fixture_workflow(), names=FIXTURE_NAMES, other_workflows={"build.yml": "ctest -j4\n"},
                gate_args=FIXTURE_GATE, source={"fx-source-c"}, source_lane={"fx-source-c"},
                cmake=FIXTURE_CMAKE)
    args.update(override)
    return script_only_problems(**args)


class ScriptOnlyGuardFixtureTests(unittest.TestCase):
    """The guard, exercised on fixture data so it needs no real exclusion to be present."""

    def test_a_correct_fixture_has_no_problems(self) -> None:
        self.assertEqual(fixture_problems(), [])

    def test_control_a_lane_still_selecting_a_name_is_reported(self) -> None:
        for lane, kwargs in (("build-asan", {"asan": "^fx-script-a$|^fx-source-c$"}),
                             ("build-ubsan", {"ubsan": "^fx-script-a$|^fx-source-c$"})):
            with self.subTest(lane=lane):
                found = fixture_problems(workflow=fixture_workflow(**kwargs))
                self.assertEqual(found, [f"{lane} still selects fx-script-b"])

    def test_control_an_unanchored_exclusion_is_reported(self) -> None:
        loose = "fx-script-a|^fx-script-b$|^fx-source-c$"
        found = fixture_problems(workflow=fixture_workflow(asan=loose))
        self.assertTrue(any("also drops" in problem for problem in found))

    def test_control_the_tsan_lane_changing_is_reported(self) -> None:
        found = fixture_problems(workflow=fixture_workflow(tsan="^fx-script-a$"))
        self.assertIn("the tsan lane selection changed", found)

    def test_control_another_workflow_excluding_a_name_is_reported(self) -> None:
        text = "ctest --exclude-regex '^fx-script-a$'\n"
        self.assertEqual(fixture_problems(other_workflows={"build.yml": text}),
                         ["build.yml excludes fx-script-a"])

    def test_control_a_name_the_required_gate_would_skip_is_reported(self) -> None:
        cmake = FIXTURE_CMAKE + 'set_tests_properties(fx-script-a PROPERTIES LABELS "slow;unit")\n'
        found = fixture_problems(cmake=cmake)
        self.assertEqual(len(found), 1)
        self.assertIn("runs in no required lane", found[0])

    def test_control_an_unregistered_name_is_reported(self) -> None:
        found = fixture_problems(cmake=FIXTURE_CMAKE.replace("fx-script-a", "fx-gone"))
        self.assertEqual(found, ["fx-script-a is not registered under test/"])

    def test_control_a_gate_that_stops_excluding_source_selftests_is_reported(self) -> None:
        found = fixture_problems(gate_args="label_exclude='slow'\n")
        self.assertEqual(found, ["the gate does not exclude the source-selftest label"])

    def test_control_a_wrong_source_lane_set_is_reported(self) -> None:
        found = fixture_problems(source_lane=set())
        self.assertEqual(found, ["the source-lane set does not match the source selftests listed"])


class SanitizerLaneScriptSelftestTests(unittest.TestCase):
    """The repository's own listed script-only selftests satisfy the guard."""

    def test_the_repository_satisfies_the_guard(self) -> None:
        gate = subprocess.run(
            [sys.executable, str(REPO / "tools" / "ci" / "ctest_gate_args.py"),
             "--event-name", "merge_group", "--runner-os", "macOS"],
            capture_output=True, text=True, encoding="utf-8", check=True).stdout
        source = {entry["name"] for entry in json.loads(
            (REPO / "tools" / "ci" / "source_selftests.json").read_text(encoding="utf-8"))["tests"]}
        cmake = "".join(path.read_text(encoding="utf-8")
                        for path in [*sorted((REPO / "test" / "cmake").glob("*.cmake")),
                                     REPO / "test" / "CMakeLists.txt"])
        workflows = {path.name: path.read_text(encoding="utf-8")
                     for path in sorted((REPO / ".github" / "workflows").glob("*.yml")) if path != WORKFLOW}
        self.assertIn(BUILD_WORKFLOW.name, workflows)
        self.assertEqual(script_only_problems(
            WORKFLOW.read_text(encoding="utf-8"), SCRIPT_ONLY_SELFTESTS, workflows, gate,
            source, set(SOURCE_LANE_SELFTESTS), cmake), [])


if __name__ == "__main__":
    sys.exit(unittest.main())
