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

import ast
import json
import re
import subprocess
import shlex
import sys
import unittest
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

# The test list selects this test on a change to the root file (script_test_inputs.py).
DECLARED_SCRIPT_INPUTS = ("CMakeLists.txt", "tools/deps/cmake_commands.py")

REPO = Path(__file__).resolve().parents[2]
WORKFLOW = REPO / ".github" / "workflows" / "sanitizers.yml"
LABEL = "gate-inventory"

sys.path.insert(0, str(REPO / "tools" / "deps"))
from cmake_commands import tokenize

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


LISTING_FLAGS = frozenset({"-N", "--show-only", "--print-labels", "-print-labels", "--help", "--version"})
SHELL_OPERATORS = frozenset({"|", "||", "&&", ";", "&", ")"})
SELECTOR_FLAGS = {
    "-R": "tests", "--tests-regex": "tests",
    "-E": "excludes", "--exclude-regex": "excludes",
    "-L": "labels", "--label-regex": "labels",
    "-LE": "label_excludes", "--label-exclude": "label_excludes",
}
# A shell expansion in a value; a bare `$` (an end anchor) is not one.
EXPANSION = re.compile(r"\$(?:\{\{|\{(\w+)\}|\((?!\))|(\w+))|`")


@dataclass
class CtestRun:
    """One ctest invocation found in workflow text."""
    text: str
    args: list[str]
    listing: bool = False
    tests: list[str] = field(default_factory=list)            # -R / --tests-regex
    excludes: list[str] = field(default_factory=list)         # -E / --exclude-regex
    labels: list[str] = field(default_factory=list)           # -L / --label-regex
    label_excludes: list[str] = field(default_factory=list)   # -LE / --label-exclude
    unresolved_labels: list[tuple[str, str]] = field(default_factory=list)  # (kind, raw value)
    unresolved_regexes: list[tuple[str, str]] = field(default_factory=list)  # (kind, raw value)


def logical_lines(workflow: str) -> list[str]:
    """Workflow lines with comment-only lines dropped and backslash continuations joined."""
    lines, current = [], ""
    for raw in workflow.splitlines():
        if not current and raw.strip().startswith("#"):
            continue
        if raw.rstrip().endswith("\\"):
            current += " " + raw.rstrip()[:-1].strip()
            continue
        lines.append((current + " " + raw.strip()).strip())
        current = ""
    if current:
        lines.append(current.strip())
    return lines


def resolve_value(value: str, variables: dict[str, str]) -> str | None:
    """`value` with known shell variables substituted, or None when it cannot be known."""
    def sub(match: re.Match) -> str:
        name = match.group(1) or match.group(2)
        if name is None or name not in variables:
            raise KeyError(match.group(0))
        return variables[name]
    try:
        return EXPANSION.sub(sub, value)
    except KeyError:
        return None


def ctest_runs(workflow: str, variables: dict[str, str] | None = None) -> list[CtestRun]:
    """Every ctest invocation in workflow text, with its test and label selectors.

    Continuation lines are joined first. A selector value that is a shell expansion is
    substituted from `variables` when known; otherwise a label selector is recorded as
    unresolved (callers fail closed) and a regex selector is left out of the analysis.
    """
    variables = variables or {}
    runs = []
    for line in logical_lines(workflow):
        if "ctest" not in line or re.match(r"(?:-\s+)?(?!run:)[\w.-]+:(?:\s|$)", line):
            continue  # a YAML key such as `id: ctest` or `name: Run ctest`, not a command
        lexer = shlex.shlex(line, posix=True)
        lexer.whitespace_split = True
        lexer.commenters = "#"
        try:
            tokens = list(lexer)
        except ValueError:
            tokens = line.split()
        i = 0
        while i < len(tokens):
            if tokens[i] != "ctest" and not tokens[i].endswith("/ctest"):
                i += 1
                continue
            j = i + 1
            while j < len(tokens) and tokens[j] not in SHELL_OPERATORS:
                j += 1
            args = tokens[i + 1:j]
            run = CtestRun(text=" ".join(tokens[i:j]), args=args,
                           listing=any(a in LISTING_FLAGS or a.startswith("--show-only=") for a in args))
            k = 0
            while k < len(args):
                flag, value = args[k], None
                if flag.startswith("--") and "=" in flag:
                    flag, value = flag.split("=", 1)
                elif flag in SELECTOR_FLAGS and k + 1 < len(args):
                    value, k = args[k + 1], k + 1
                k += 1
                if flag not in SELECTOR_FLAGS or value is None:
                    continue
                kind = SELECTOR_FLAGS[flag]
                resolved = resolve_value(value, variables)
                if resolved is None:
                    if kind in ("labels", "label_excludes"):
                        run.unresolved_labels.append((kind, value))
                    else:
                        run.unresolved_regexes.append((kind, value))
                else:
                    getattr(run, kind).append(resolved)
            runs.append(run)
            i = j
    return runs


def step_text(workflow: str, step_id: str) -> str | None:
    """The text of the workflow step with `id: step_id`, or None."""
    lines = workflow.splitlines()
    for i, line in enumerate(lines):
        match = re.fullmatch(rf"(\s*)id:\s*{re.escape(step_id)}\s*", line)
        if not match:
            continue
        item = len(match.group(1)) - 2
        start = i
        while start > 0 and not re.match(rf"\s{{{item}}}- ", lines[start]):
            start -= 1
        end = i + 1
        while end < len(lines) and not (
                lines[end].strip() and len(lines[end]) - len(lines[end].lstrip()) <= item
                and not lines[end].lstrip().startswith("#")):
            end += 1
        return "\n".join(lines[start:end])
    return None


def ctest_commands(workflow: str) -> list[str]:
    return [run.text for run in ctest_runs(workflow)]


def test_labels(name: str, cmake: str) -> set[str] | None:
    """The labels cmake gives test `name`, or None when they cannot be known statically."""
    registered = re.search(rf"add_test\(\s*NAME\s+{re.escape(name)}\b", cmake) is not None
    values = []
    for block in re.findall(r"set_tests_properties\(([^)]*)\)", cmake, re.S):
        if name in block.split():
            registered = True
            values += re.findall(r'LABELS\s+("[^"]*"|[^\s)]+)', block)
    for tests, value in re.findall(
            r"set_property\(\s*TEST\s+([^)]*?)\s+(?:APPEND\s+)?PROPERTY\s+LABELS\s+([^)]*)\)", cmake, re.S):
        if name in tests.split():
            registered = True
            values.append(value)
    if not registered or any("$" in value for value in values):
        return None
    return {label for value in values for label in value.strip('"').replace('"', " ").replace(";", " ").split()}


def unselected(run: CtestRun, name: str, labels_of: Callable[[str], set[str] | None],
               include: bool = True) -> list[str]:
    """Why ctest would not run `name` under `run` (empty when it would), as ctest decides.

    Regexes are searched, not matched. Repeated selectors are read pessimistically: any
    exclude that matches drops the name, any include that does not match drops it. With
    include=False only the exclusions (-E, -LE) are read: a run that names a subset on
    purpose (a lifecycle lane, a diagnostic) is not an exclusion. A label selector that
    cannot be resolved statically counts as dropping the name, and so does a name regex
    that cannot (an exclusion always; an include when include=True).
    """
    reasons = []

    def search(regex: str, text: str) -> bool | None:
        try:
            return re.search(regex, text) is not None
        except re.error:
            return None

    for kind, raw in run.unresolved_regexes:
        if kind == "excludes" or include:
            reasons.append(f"its name selector {raw!r} cannot be resolved statically")
    for regex in run.excludes:
        if search(regex, name) is not False:
            reasons.append(f"-E {regex!r} excludes it")
    if include:
        for regex in run.tests:
            if search(regex, name) is not True:
                reasons.append(f"-R {regex!r} does not select it")
    kinds = {kind for kind, _ in run.unresolved_labels} | {
        kind for kind, regexes in (("labels", run.labels), ("label_excludes", run.label_excludes)) if regexes}
    if not include:
        kinds.discard("labels")
    if kinds:
        known = labels_of(name)
        if known is None or any(k in kinds for k, _ in run.unresolved_labels):
            reasons.append("its label selection cannot be resolved statically")
        else:
            for regex in run.label_excludes:
                if any(search(regex, label) is not False for label in known):
                    reasons.append(f"-LE {regex!r} excludes its labels {sorted(known)}")
            if include:
                for regex in run.labels:
                    if not any(search(regex, label) is True for label in known):
                        reasons.append(f"-L {regex!r} does not select its labels {sorted(known)}")
    return reasons


def sanitizer_problems(workflow: str, members: set[str]) -> list[str]:
    problems = []
    runs = [run for run in ctest_runs(workflow) if not run.listing]
    if not runs:
        return ["no ctest invocation found in the sanitizer workflow"]
    for run in runs:
        command, args = run.text, run.args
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
        self.assertGreaterEqual(len(commands), 5)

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


PYTHON_ONLY_SELFTESTS = (
    "deps-audit-vellum-drift-selftest",
    "clean-lane-builds-core-selftest",
    "clean-lane-builds-removal-selftest",
    "clean-lane-builds-integrity-selftest",
    "format-core-public-headers-ui-free-closure",
)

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
    found = [regex for run in ctest_runs(workflow) if build_dir in run.args for regex in run.excludes]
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
        old = self.regex()
        for alternative in (
            "|^deps-audit-vellum-drift-selftest$",
            "|^clean-lane-builds-(core|removal|integrity)-selftest$",
            "|^format-core-public-headers-ui-free-closure$",
        ):
            old = old.replace(alternative, "")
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
                         source: set[str], source_lane: set[str], cmake: str,
                         full_suite: frozenset[str] = frozenset(),
                         required_steps: dict[str, str] | None = None) -> list[str]:
    """Policy for script-only selftests: out of ASan/UBSan, never out of a required lane.

    Exclusions (-E, -LE) are read in every other workflow. Include selectors (-R, -L) are
    read too in the workflows named by `full_suite`, which must run every listed name;
    the repository has none, because its other lanes each select a subset by design.
    `required_steps` maps a workflow to the id of its required full-suite step: every ctest
    run in that step must select every listed name that is not a source selftest, include
    selectors included. The gate's own label exclusion is read through the same evaluator.
    A selector that cannot be resolved statically fails closed.
    """
    problems = []
    for build_dir in ("build-asan", "build-ubsan"):
        regex = exclude_regex(workflow, build_dir)
        for name in names:
            if selected(regex, name):
                problems.append(f"{build_dir} still selects {name}")
            for lookalike in (f"{name}-negative", f"pre-{name}"):
                if not selected(regex, lookalike):
                    problems.append(f"{build_dir} exclusion of {name} also drops {lookalike}")
    gate_label = re.search(r"label_exclude='([^']*)'", gate_args)
    variables = {"label_exclude": gate_label.group(1)} if gate_label else {}

    def labels_of(name: str) -> set[str] | None:
        return test_labels(name, cmake)

    # TSan runs a named subset by design; the policy is only that no exclusion reaches the listed names.
    for run in ctest_runs(workflow, variables):
        if "build-tsan" in run.args and not run.listing and any(
                unselected(run, name, labels_of, include=False) for name in names):
            problems.append("the tsan lane selection changed")
            break
    for wf, text in other_workflows.items():
        for run in ctest_runs(text, variables):
            if run.listing:
                continue
            for name in names:
                for reason in unselected(run, name, labels_of, include=wf in full_suite):
                    problems.append(f"{wf} excludes {name}: {reason}")
        for name in names:
            if not any(p.startswith(f"{wf} excludes {name}") for p in problems) and (
                    f"^{name}$" in text or re.search(rf"(?:exclude-regex|-E)\b[^\n]*{re.escape(name)}", text)):
                problems.append(f"{wf} excludes {name}")
    required_runs = [CtestRun(text="the gate label exclusion", args=[],
                              label_excludes=[gate_label.group(1)] if gate_label else [])]
    for wf, step in (required_steps or {}).items():
        body = step_text(other_workflows.get(wf, ""), step)
        runs = [r for r in ctest_runs(body or "", variables) if not r.listing]
        if not runs:
            problems.append(f"{wf} has no ctest run in its required step {step!r}")
        required_runs += runs
    match = gate_label
    if not match or "source-selftest" not in match.group(1).split("|"):
        problems.append("the gate does not exclude the source-selftest label")
        return problems
    if {n for n in names if n in source} != set(source_lane):
        problems.append("the source-lane set does not match the source selftests listed")
    for name in names:
        registered = [m.group(1) for m in re.finditer(r"set_tests_properties\(([^)]*)\)", cmake, re.S)
                      if re.search(rf"(?:^|\s){re.escape(name)}(?:\s|$)", m.group(1))]
        if not (registered or re.search(rf"add_test\(\s*NAME\s+{re.escape(name)}\b", cmake)):
            problems.append(f"{name} is not registered under test/")
            continue
        if name in source:
            continue
        for run in required_runs:
            for reason in unselected(run, name, labels_of):
                problems.append(f"{name} runs in no required lane: {run.text}: {reason}")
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
        found = fixture_problems(other_workflows={"build.yml": text})
        self.assertEqual(len(found), 1)
        self.assertTrue(found[0].startswith("build.yml excludes fx-script-a"), found)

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


class CtestSelectorControlTests(unittest.TestCase):
    """Each form of ctest selection the guard must read, with a control that fails without it."""

    def other(self, text: str, **kwargs) -> list[str]:
        return fixture_problems(other_workflows={"x.yml": text}, full_suite=frozenset({"x.yml"}), **kwargs)

    def test_the_parser_joins_continuations_and_reads_every_selector(self) -> None:
        text = ("        run: |\n"
                "          # ctest -R ignored\n"
                "          ctest --test-dir b -j4 \\\n"
                "            --tests-regex 'a|b' -E '^c$' \\\n"
                "            -L slow --label-exclude 'x|y' && echo done\n")
        [run] = ctest_runs(text)
        self.assertEqual((run.tests, run.excludes, run.labels, run.label_excludes),
                         (["a|b"], ["^c$"], ["slow"], ["x|y"]))

    def test_control_tsan_regex_exclusion_of_a_listed_name_is_reported(self) -> None:
        for regex in ("^fx-script-.*$", "fx-script-[ab]", "script"):
            with self.subTest(regex=regex):
                self.assertIn("the tsan lane selection changed",
                              fixture_problems(workflow=fixture_workflow(tsan=regex)))

    def test_control_tsan_exclusion_through_a_continued_short_flag_is_reported(self) -> None:
        tsan = ("          ctest --test-dir build-tsan -j1 \\\n"
                "            -R 'Timer' \\\n"
                "            -E '^fx-source-.*$'\n")
        workflow = fixture_workflow().replace(
            "          ctest --test-dir build-tsan --output-on-failure \\\n"
            "            --exclude-regex 'other'\n", tsan)
        self.assertIn(tsan, workflow)
        self.assertIn("the tsan lane selection changed", fixture_problems(workflow=workflow))

    def test_a_tsan_regex_that_matches_no_listed_name_is_fine(self) -> None:
        self.assertEqual(fixture_problems(workflow=fixture_workflow(tsan="Timer|^other-.*$")), [])

    def test_control_an_exclude_regex_in_another_workflow_is_reported(self) -> None:
        found = self.other("ctest --test-dir b -E '^fx-script-.*$'\n")
        self.assertEqual(sorted(p.split(":")[0] for p in found),
                         ["x.yml excludes fx-script-a", "x.yml excludes fx-script-b"])

    def test_control_an_include_only_regex_dropping_a_name_is_reported(self) -> None:
        found = self.other("          ctest --test-dir b -R 'Timer|fx-script-a'\n")
        self.assertEqual(sorted(p.split(":")[0] for p in found),
                         ["x.yml excludes fx-script-b", "x.yml excludes fx-source-c"])
        self.assertEqual(self.other("          ctest --test-dir b --tests-regex 'fx-'\n"), [])

    def test_control_a_label_include_dropping_a_name_is_reported(self) -> None:
        # fx-script-b is labelled `unit`, the others carry no label.
        found = self.other("ctest --test-dir b -L unit\n")
        self.assertEqual(sorted(p.split(":")[0] for p in found),
                         ["x.yml excludes fx-script-a", "x.yml excludes fx-source-c"])

    def test_control_a_label_exclude_dropping_a_name_is_reported(self) -> None:
        found = self.other("ctest --test-dir b --label-exclude 'perf|unit'\n")
        self.assertEqual([p.split(":")[0] for p in found], ["x.yml excludes fx-script-b"])
        self.assertEqual(self.other("ctest --test-dir b -LE 'perf'\n"), [])

    def test_control_a_label_that_cannot_be_resolved_fails_closed(self) -> None:
        found = self.other("ctest --test-dir b -L \"$WANTED\"\n")
        self.assertEqual(len(found), 3)
        self.assertTrue(all("cannot be resolved statically" in p for p in found), found)
        cmake = FIXTURE_CMAKE + 'set_tests_properties(fx-script-a PROPERTIES LABELS "${LABEL_VAR}")\n'
        found = [p for p in self.other("ctest --test-dir b -LE perf\n", cmake=cmake) if p.startswith("x.yml")]
        self.assertEqual([p.split(":")[0] for p in found], ["x.yml excludes fx-script-a"])

    def test_a_subset_lane_outside_the_full_suite_is_not_an_exclusion(self) -> None:
        text = "ctest --test-dir b -R 'Timer' -L lifecycle\n"
        self.assertEqual(fixture_problems(other_workflows={"x.yml": text}), [])
        self.assertEqual({p.split(":")[0] for p in self.other(text)},
                         {f"x.yml excludes {n}" for n in FIXTURE_NAMES})

    def test_control_an_unresolvable_label_exclude_fails_closed_in_any_workflow(self) -> None:
        found = fixture_problems(other_workflows={"x.yml": 'ctest --test-dir b -LE "$SKIP"\n'})
        self.assertEqual(len(found), 3)

    def test_control_a_continued_command_is_read_whole(self) -> None:
        text = ("          ctest --test-dir b --output-on-failure \\\n"
                "            --timeout 120 \\\n"
                "            --exclude-regex \\\n"
                "            'fx-script-[b]'\n")
        self.assertEqual([p.split(":")[0] for p in self.other(text)], ["x.yml excludes fx-script-b"])

    def test_the_gate_label_variable_is_resolved_and_listings_are_skipped(self) -> None:
        text = ('ctest --test-dir b -N -R nothing --exclude-regex "$exclude"\n'
                'ctest --test-dir b -LE "$label_exclude" --exclude-regex "Timer"\n')
        self.assertEqual(self.other(text), [])

    def test_control_an_exclusion_regex_that_cannot_be_resolved_fails_closed(self) -> None:
        text = 'ctest --test-dir b -LE "$label_exclude" --exclude-regex "$exclude"\n'
        for kwargs in ({}, {"full_suite": frozenset()}):
            with self.subTest(kwargs=kwargs):
                found = fixture_problems(other_workflows={"x.yml": text}, **kwargs)
                self.assertEqual({p.split(":")[0] for p in found},
                                 {f"x.yml excludes {n}" for n in FIXTURE_NAMES})
                self.assertTrue(all("cannot be resolved statically" in p for p in found), found)

    def test_control_an_include_regex_that_cannot_be_resolved_fails_closed(self) -> None:
        found = self.other('ctest --test-dir b -R "$pattern"\n')
        self.assertEqual(len(found), 3)
        self.assertEqual(fixture_problems(other_workflows={"x.yml": 'ctest --test-dir b -R "$pattern"\n'}), [])


REQUIRED_STEP = (
    "      - name: Test\n"
    "        id: ctest\n"
    "        run: |\n"
    "          ctest --test-dir b -N -R nothing\n"
    "          ctest --test-dir b -C Release -LE \"$label_exclude\" \\\n"
    "            --exclude-regex 'Timer' {extra}\n"
    "      - name: After\n"
    "        run: ctest --test-dir b -R 'only-this'\n")


class RequiredStepTests(unittest.TestCase):
    """The required full-suite step is read with include selectors, through the one evaluator."""

    def problems(self, extra: str = "", workflow: str | None = None) -> list[str]:
        text = workflow if workflow is not None else REQUIRED_STEP.format(extra=extra)
        return fixture_problems(other_workflows={"build.yml": text}, required_steps={"build.yml": "ctest"})

    def test_the_step_text_is_cut_at_the_next_step(self) -> None:
        body = step_text(REQUIRED_STEP.format(extra=""), "ctest")
        self.assertIn("--exclude-regex 'Timer'", body)
        self.assertNotIn("only-this", body)
        self.assertIsNone(step_text(REQUIRED_STEP, "nope"))

    def test_a_required_step_selecting_every_name_is_fine(self) -> None:
        self.assertEqual(self.problems(), [])

    def test_control_an_include_regex_in_the_required_step_is_reported(self) -> None:
        found = self.problems("-R 'Timer'")
        self.assertEqual(len(found), 2)  # the two script names; the source name rides its own lane
        self.assertTrue(all("-R 'Timer' does not select it" in p for p in found), found)

    def test_control_a_label_include_in_the_required_step_is_reported(self) -> None:
        self.assertEqual(len(self.problems("-L lifecycle")), 2)

    def test_control_an_unresolved_exclusion_in_the_required_step_fails_closed(self) -> None:
        found = self.problems(workflow=REQUIRED_STEP.format(extra="").replace("'Timer'", '"$exclude"'))
        self.assertTrue(any("runs in no required lane" in p and "cannot be resolved" in p for p in found), found)

    def test_control_a_missing_required_step_is_reported(self) -> None:
        found = self.problems(workflow="      - name: x\n        run: ctest -R a\n")
        self.assertEqual(found, ["build.yml has no ctest run in its required step 'ctest'"])

    def test_control_the_gate_label_check_reads_label_regexes(self) -> None:
        # The previous check compared exact label names; a gate regex such as `^unit$` excludes `unit`.
        found = fixture_problems(gate_args="label_exclude='^unit$|source-selftest'\n")
        self.assertEqual(len(found), 1)
        self.assertIn("fx-script-b runs in no required lane", found[0])

    def test_the_repository_build_workflow_has_a_required_step_that_cannot_be_resolved(self) -> None:
        # build.yml assembles its --exclude-regex in the shell, quarantine file included, so no
        # listed name can be proven selected there. Documented here so the follow-up that lists names
        # resolves that first instead of discovering it as a red guard.
        text = BUILD_WORKFLOW.read_text(encoding="utf-8")
        body = step_text(text, "ctest")
        self.assertIsNotNone(body)
        runs = [r for r in ctest_runs(body, {"label_exclude": "slow"}) if not r.listing]
        self.assertTrue(runs)
        self.assertTrue(all(r.unresolved_regexes for r in runs))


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
            source, set(SOURCE_LANE_SELFTESTS), cmake,
            required_steps={BUILD_WORKFLOW.name: "ctest"}), [])


def unregistered_test_classes(cmake: str, module: str, source: str) -> set[str]:
    """Classes of a module that CTest runs class by class, but that no entry names."""
    class_arg = re.compile(rf"{re.escape(module)}\.(\w+)")
    named = set()
    for command in tokenize(cmake):
        if command.name != "add_test":
            continue
        args = command.values()
        if args[:1] != ["NAME"] or args[2:3] != ["COMMAND"]:
            continue
        for arg in args[3:]:
            if arg in {"CONFIGURATIONS", "WORKING_DIRECTORY", "COMMAND_EXPAND_LISTS"}:
                break
            if match := class_arg.fullmatch(arg):
                named.add(match[1])
    classes = {node.name: node for node in ast.parse(source).body if isinstance(node, ast.ClassDef)}

    def has_tests(name: str, visiting: set[str] | None = None) -> bool:
        visiting = set() if visiting is None else visiting
        if name in visiting or name not in classes:
            return False
        visiting.add(name)
        node = classes[name]
        return any(isinstance(item, (ast.FunctionDef, ast.AsyncFunctionDef))
                   and item.name.startswith("test") for item in node.body) or any(
                       isinstance(base, ast.Name) and has_tests(base.id, visiting)
                       for base in node.bases)

    with_tests = {name for name in classes if has_tests(name)}
    return with_tests - named


class SplitSelftestRegistrationTests(unittest.TestCase):
    """clean-lane-builds is registered as three lists of classes; a class in no list never runs."""

    MODULE = "test_clean_lane_builds"

    def setUp(self) -> None:
        self.cmake = "\n".join(cmake_texts().values())
        self.source = (REPO / "tools/scripts/test_clean_lane_builds.py").read_text(encoding="utf-8")

    def test_every_class_with_tests_is_registered(self) -> None:
        self.assertEqual(unregistered_test_classes(self.cmake, self.MODULE, self.source), set())

    def test_missing_registrations_are_reported(self) -> None:
        cmake = 'message(STATUS "add_test(NAME ignored COMMAND python -m unittest test_clean_lane_builds.BuildGuards)")'
        missing = unregistered_test_classes(cmake, self.MODULE, self.source)
        self.assertIn("BuildGuards", missing)

    def test_control_a_new_class_is_reported(self) -> None:
        source = self.source + "\n\nclass Added(Removal):\n    def test_x(self):\n        pass\n"
        self.assertEqual(unregistered_test_classes(self.cmake, self.MODULE, source), {"Added"})

    def test_inherited_tests_are_discovered_and_comments_do_not_register(self) -> None:
        source = "class Base:\n    def test_x(self):\n        pass\n\nclass Child(Base):\n    pass\n"
        cmake = ('add_test(NAME core COMMAND python -m unittest test_clean_lane_builds.Base)\n'
                 '# add_test(NAME ignored COMMAND python -m unittest test_clean_lane_builds.Child)\n'
                 'message(STATUS "test_clean_lane_builds.Child")\n')
        self.assertEqual(unregistered_test_classes(cmake, self.MODULE, source), {"Child"})


if __name__ == "__main__":
    sys.exit(unittest.main())
