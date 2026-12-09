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

import copy
import contextlib
import io
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import yaml

from required_check_machinery import CONTEXT_PRODUCERS, required_contexts


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
WORKFLOW = REPO_ROOT / ".github" / "workflows" / "workflow-lint.yml"
sys.path.insert(0, str(REPO_ROOT / "tools/ci"))
import vellum_product_smoke as product_smoke  # noqa: E402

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


# Jobs whose name or matrix is computed at run time by an earlier job, so no
# static reading can bound it. Everything else that cannot be resolved fails
# closed (see _name_patterns). Each entry was read by hand: build.yml keeps
# `macos` as a literal alternative and its other legs are named
# `<matrix.name> [<provider>]`; the control-shipping legs are
# macos-universal, linux-x64, linux-arm64 and windows-x64. The suppression is a
# blind spot: control-shipping-native.yml is not a registered producer, so
# a computed leg named after a required context there goes unseen until the
# generator is read again.
REVIEWED_COMPUTED_NAMES = {
    (".github/workflows/build.yml", "build"),
    (".github/workflows/control-shipping-native.yml", "native"),
}

_MATRIX_REF = re.compile(r"\s*matrix\.([\w-]+)\s*")
_MAX_EXPANSIONS = 500
_NULLS = ("", "~", "null", "Null", "NULL")


def _matrix_values(matrix: object) -> dict[str, list[str]]:
    """Every literal value each matrix key can take (axes plus include entries).

    A key whose values are not all plain strings is left out, so a reference to
    it stays unresolved. Exclusions are ignored: over-approximating is safe.
    """
    if not isinstance(matrix, dict):
        return {}
    values: dict[str, list[str]] = {}
    unresolved: set[str] = set()

    def add(key: str, value: object) -> None:
        key = key.lower()
        if isinstance(value, str):
            values.setdefault(key, []).append(value)
        else:
            unresolved.add(key)

    for key, axis in matrix.items():
        if key in ("include", "exclude"):
            continue
        if isinstance(axis, list):
            for value in axis:
                add(key, value)
        else:
            unresolved.add(key.lower())
    include = matrix.get("include")
    if isinstance(include, list):
        for entry in include:
            if isinstance(entry, dict):
                for key, value in entry.items():
                    add(key, value)
    elif include is not None:
        # A string (for example fromJson) or other shape: any key may be set.
        return {}
    resolved = {k: v for k, v in values.items() if k not in unresolved}
    for key, texts in resolved.items():
        # A key some combination does not define, and a YAML null, render as
        # an empty string. The loader hands null back as text, so any spelling
        # of it counts as possibly empty (over-approximating is safe).
        if include is not None or any(t in _NULLS for t in texts):
            texts.append("")
    return resolved


_WILDCARD = None  # stands for "any text" in the value sets below
_QUOTED = re.compile(r"'((?:[^']|'')*)'", re.DOTALL)
_COMPARISON = re.compile(r"==|!=|<=|>=|<|>")


def _split_top(expr: str, seps: tuple[str, ...]) -> list[str]:
    """Split on separators outside quotes and brackets."""
    parts: list[str] = []
    depth, start, i, quoted = 0, 0, 0, False
    while i < len(expr):
        ch = expr[i]
        if quoted:
            quoted = ch != "'"  # a doubled quote reopens on the next character
        elif ch == "'":
            quoted = True
        elif ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        elif depth == 0:
            sep = next((s for s in seps if expr.startswith(s, i)), None)
            if sep:
                parts.append(expr[start:i])
                start = i + len(sep)
                i = start
                continue
        i += 1
    parts.append(expr[start:])
    return [p.strip() for p in parts]


def _expression_values(expr: str, values: dict[str, list[str]]) -> set[str | None]:
    """Literal texts an expression can evaluate to; None means any text."""
    expr = expr.strip()
    alternatives: set[str | None] = set()
    for chain in _split_top(expr, ("||",)):
        operands = _split_top(chain, ("&&",))
        operand = operands[-1]
        for earlier in operands[:-1]:
            # `a && b` is the first falsy operand, or b: collect what `a` can be
            # when falsy (an unresolved reference may be empty, 0 or false).
            alternatives |= _falsy_values(earlier)
        if operand.startswith("(") and _balanced(operand):
            alternatives |= _expression_values(operand[1:-1], values)
        elif _QUOTED.fullmatch(operand):
            alternatives.add(operand[1:-1].replace("''", "'"))
        elif operand in ("true", "false", "null") or re.fullmatch(r"-?\d+(\.\d+)?", operand):
            alternatives.add("" if operand == "null" else operand)
        elif operand.startswith("!") or len(_split_top(operand, ("==", "!=", "<=", ">=", "<", ">"))) > 1:
            alternatives |= {"true", "false"}
        elif (ref := _MATRIX_REF.fullmatch(operand)) and ref.group(1).lower() in values:
            alternatives |= set(values[ref.group(1).lower()])
        elif (call := re.fullmatch(r"format\((.*)\)", operand, re.DOTALL)):
            alternatives |= _format_values(_split_top(call.group(1), (",",)), values)
        else:
            alternatives.add(_WILDCARD)
    return alternatives


def _falsy_values(operand: str) -> set[str | None]:
    if _QUOTED.fullmatch(operand):
        return {""} if operand == "''" else set()
    if operand == "null":
        return {""}
    if operand == "false" or operand == "0":
        return {operand}
    if operand == "true" or re.fullmatch(r"-?\d+(\.\d+)?", operand):
        return set()
    return {"", "false", "0"}


def _find_expressions(name: str) -> list[tuple[int, int, str]]:
    """Locate each `${{ ... }}`; a `}}` inside a quoted string does not end it."""
    found = []
    pos = 0
    while (start := name.find("${{", pos)) != -1:
        i, quoted = start + 3, False
        while i < len(name):
            ch = name[i]
            if quoted:
                quoted = ch != "'"
            elif ch == "'":
                quoted = True
            elif name.startswith("}}", i):
                break
            i += 1
        end = min(i + 2, len(name))
        found.append((start, end, name[start + 3:i]))
        pos = end
    return found


def _balanced(text: str) -> bool:
    """True when the first bracket of `text` closes only at its last character."""
    depth, quoted = 0, False
    for i, ch in enumerate(text):
        if quoted:
            quoted = ch != "'"
        elif ch == "'":
            quoted = True
        elif ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0 and i != len(text) - 1:
                return False
    return depth == 0


def _format_values(args: list[str], values: dict[str, list[str]]) -> set[str | None]:
    template = _QUOTED.fullmatch(args[0]) if args else None
    if not template:
        return {_WILDCARD}
    results: set[str | None] = {template.group(1).replace("''", "'")}
    for index, arg in enumerate(args[1:]):
        options = _expression_values(arg, values)
        results = {
            None if r is None or o is None
            else r.replace("{%d}" % index, o)
            for r in results for o in options
        }
        if len(results) > _MAX_EXPANSIONS:
            return {_WILDCARD}
    return results


def _name_patterns(
    name: str, matrix: object, wildcards: bool = True
) -> list[re.Pattern[str]]:
    """Regexes covering every display name a job `name` can evaluate to.

    Conditional literals and `matrix.key` references are resolved to the values
    they can take. Whatever cannot be resolved becomes a wildcard, so an
    unresolved dynamic name fails closed: it counts as producing every context
    its literal text could still match.
    """
    values = _matrix_values(matrix)
    pieces: list[list[str]] = []
    cursor = 0
    for start, end, expression in _find_expressions(name):
        pieces.append([re.escape(name[cursor:start])])
        options = _expression_values(expression, values)
        pieces.append(
            [".*" if o is None else re.escape(o) for o in options if wildcards or o is not None]
        )
        cursor = end
    pieces.append([re.escape(name[cursor:])])
    patterns = [""]
    for alternatives in pieces:
        patterns = [p + a for p in patterns for a in alternatives]
        if len(patterns) > _MAX_EXPANSIONS:
            return [re.compile(".*")]
    return [re.compile(p, re.DOTALL) for p in patterns]


def _job_produces(
    key: str, job: object, context: str, wildcards: bool = True
) -> bool:
    """True when a job can show up as the check named `context`.

    Covers the job key, a literal `name`, an expression name (matrix values
    resolved, anything else fail closed), the `key (values)` suffix GitHub adds
    to an unnamed matrix job, and the `caller / callee` form of a job that
    calls a reusable workflow.
    """
    if key == context:
        return True
    if not isinstance(job, dict):
        return False
    if "<<" in job:
        return True  # merge keys are not expanded by the loader: fail closed
    name = job.get("name")
    if name is not None and not isinstance(name, str):
        return True
    strategy = job.get("strategy")
    matrix = strategy.get("matrix") if isinstance(strategy, dict) else None
    patterns = (
        _name_patterns(name, matrix, wildcards) if isinstance(name, str) and name
        else [re.compile(re.escape(key))]
    )
    if name is None and matrix is not None:
        patterns = [re.compile(re.escape(key) + r" \(.*\)", re.DOTALL)]
    if "uses" in job:
        patterns = patterns + [
            re.compile(p.pattern + r" / .*", re.DOTALL) for p in patterns
        ] + [re.compile(re.escape(key) + r" / .*", re.DOTALL)]
    return any(p.fullmatch(context) for p in patterns)


def workflows_producing(repo: Path, contexts: list[str]) -> dict[str, set[str]]:
    """Map each workflow file under .github/workflows to the contexts its jobs produce."""
    found: dict[str, set[str]] = {}
    for file in sorted((repo / ".github" / "workflows").glob("*.y*ml")):
        workflow = yaml.load(file.read_text(encoding="utf-8"), Loader=yaml.BaseLoader)
        jobs = workflow.get("jobs") if isinstance(workflow, dict) else None
        if not isinstance(jobs, dict):
            continue
        for context in contexts:
            relative = file.relative_to(repo).as_posix()
            if any(
                _job_produces(k, j, context, (relative, k) not in REVIEWED_COMPUTED_NAMES)
                for k, j in jobs.items()
            ):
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
    if isinstance(triggers, str):
        if not triggers:
            raise ValueError(f"{path}: `on` is empty")
        return set()
    if isinstance(triggers, list):
        if not triggers or not all(isinstance(t, str) and t for t in triggers):
            raise ValueError(f"{path}: `on` list must hold event names (strings)")
        return set()
    if not isinstance(triggers, dict):
        raise ValueError(f"{path}: `on` must be a string, list or mapping")
    if "<<" in triggers:
        raise ValueError(f"{path}: `on` must not use YAML merge keys")
    if "pull_request" not in triggers:
        return set()
    pull_request = triggers["pull_request"]
    if pull_request is None or pull_request == "":
        return set()
    if not isinstance(pull_request, dict):
        raise ValueError(f"{path}: on.pull_request must be a mapping or empty")
    if "<<" in pull_request:
        raise ValueError(f"{path}: on.pull_request must not use YAML merge keys")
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

    def test_malformed_top_level_on_is_rejected(self) -> None:
        path = ".github/workflows/x.yml"
        for text in (
            "on:\n  - pull_request:\n      types: [edited]\n",
            "on: [pull_request, {pull_request: {types: [edited]}}]\n",
            "on: [pull_request, [push]]\n",
            "on: []\n",
            "on:\n",
            "on: ''\n",
            "on:\n  <<: {pull_request: {types: [edited]}}\n",
            "on:\n  pull_request:\n    <<: {types: [edited]}\n",
        ):
            with self.subTest(text=text), self.assertRaises(ValueError):
                forbidden_pull_request_types(path, _load(text))

    def test_event_shorthand_forms_are_valid(self) -> None:
        path = ".github/workflows/x.yml"
        for text in (
            "on: push\n",
            "on: [push, pull_request, merge_group]\n",
            "on:\n  push:\n  pull_request:\n  merge_group:\n",
            "on:\n  workflow_call:\n",
        ):
            with self.subTest(text=text):
                self.assertEqual(forbidden_pull_request_types(path, _load(text)), set())

    def _producers(self, **files: str) -> dict[str, set[str]]:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            workflows = repo / ".github" / "workflows"
            workflows.mkdir(parents=True)
            for name, text in files.items():
                (workflows / f"{name}.yml").write_text(text, encoding="utf-8")
            return workflows_producing(repo, ["macos", "drift-fast"])

    def test_matrix_derived_job_names_are_resolved(self) -> None:
        head = "on: pull_request\njobs:\n  g:\n    runs-on: x\n"
        found = self._producers(
            listed=head + "    strategy:\n      matrix:\n        context: [macos, other]\n"
            "    name: ${{ matrix.context }}\n",
            included=head + "    strategy:\n      matrix:\n        os: [a]\n"
            "        include:\n          - context: drift-fast\n"
            "    name: ${{ matrix.context }}\n",
            padded=head + "    strategy:\n      matrix:\n        c: [macos]\n"
            "    name: ${{ matrix.c }}\n",
            formatted=head + "    strategy:\n      matrix:\n        c: [mac, x]\n        d: [os]\n"
            "    name: ${{ format('{0}{1}', matrix.c, matrix.d) }}\n",
            ternary=head + "    name: ${{ github.event_name == 'x' && 'macos' || 'y' }}\n",
            parenthesised=head + "    name: ${{ (github.ref == 'a') && ('drift-fast') || 'y' }}\n",
        )
        self.assertEqual(found[".github/workflows/listed.yml"], {"macos"})
        self.assertEqual(found[".github/workflows/included.yml"], {"drift-fast"})
        self.assertEqual(found[".github/workflows/padded.yml"], {"macos"})
        self.assertEqual(found[".github/workflows/formatted.yml"], {"macos"})
        self.assertEqual(found[".github/workflows/ternary.yml"], {"macos"})
        self.assertEqual(found[".github/workflows/parenthesised.yml"], {"drift-fast"})

    def test_unresolved_dynamic_names_fail_closed(self) -> None:
        head = "on: pull_request\njobs:\n  g:\n    runs-on: x\n"
        found = self._producers(
            fromjson=head + "    strategy:\n      matrix: ${{ fromJSON(needs.a.outputs.m) }}\n"
            "    name: ${{ matrix.context }}\n",
            inputs=head + "    name: ${{ inputs.which }}\n",
            unknown_key=head + "    strategy:\n      matrix:\n        a: [b]\n"
            "    name: ${{ matrix.context }}\n",
            nonscalar=head + "    strategy:\n      matrix:\n        context: [{a: b}]\n"
            "    name: ${{ matrix.context }}\n",
            merged="on: pull_request\nx-base: &base\n  name: macos\n"
            "jobs:\n  g:\n    <<: *base\n    runs-on: x\n",
        )
        everything = {"macos", "drift-fast"}
        for name in ("fromjson", "inputs", "unknown_key", "nonscalar", "merged"):
            with self.subTest(name=name):
                self.assertEqual(found[f".github/workflows/{name}.yml"], everything)

    def test_names_that_render_empty_or_falsy_are_resolved(self) -> None:
        head = "on: pull_request\njobs:\n  g:\n    runs-on: x\n"
        found = self._producers(
            falsy_and=head + "    name: macos${{ github.head_ref && '-pr' }}\n",
            sparse_include=head + "    strategy:\n      matrix:\n        os: [a, b]\n"
            "        include:\n          - os: a\n            suffix: -x\n"
            "    name: macos${{ matrix.suffix }}\n",
            overwritten_axis=head + "    strategy:\n      matrix:\n        c: [a]\n"
            "        s: [-x]\n        include:\n          - c: b\n"
            "    name: macos${{ matrix.s }}\n",
            yaml_null=head + "    strategy:\n      matrix:\n        s: [~, -x]\n"
            "    name: macos${{ matrix.s }}\n",
            quoted_close=head + "    name: ${{ '}}' && 'macos' }}\n",
        )
        for name in ("falsy_and", "sparse_include", "overwritten_axis", "yaml_null",
                     "quoted_close"):
            with self.subTest(name=name):
                self.assertEqual(found[f".github/workflows/{name}.yml"], {"macos"})

    def test_dynamic_names_that_cannot_match_are_not_producers(self) -> None:
        head = "on: pull_request\njobs:\n  g:\n    runs-on: x\n"
        found = self._producers(
            prefixed=head + "    name: Analyze ${{ matrix.language }}\n"
            "    strategy:\n      matrix:\n        language: [cpp]\n",
            computed=head + "    name: Build ${{ inputs.x }}\n",
            boolean=head + "    name: ${{ github.event_name == 'macos' }}\n"
            "    strategy:\n      matrix:\n        context: [other]\n",
        )
        self.assertEqual(found, {})

    def test_unnamed_matrix_and_reusable_callers_are_producers(self) -> None:
        found = self._producers(
            unnamed="on: pull_request\njobs:\n  macos:\n    runs-on: x\n"
            "    strategy:\n      matrix:\n        v: [1, 2]\n",
            caller="on: pull_request\njobs:\n  g:\n    name: macos\n"
            "    uses: ./.github/workflows/callee.yml\n",
            keyed="on: pull_request\njobs:\n  drift-fast:\n"
            "    uses: ./.github/workflows/callee.yml\n",
        )
        self.assertEqual(found[".github/workflows/unnamed.yml"], {"macos"})
        self.assertEqual(found[".github/workflows/caller.yml"], {"macos"})
        self.assertEqual(found[".github/workflows/keyed.yml"], {"drift-fast"})
        with tempfile.TemporaryDirectory() as tmp:
            workflows = Path(tmp) / ".github" / "workflows"
            workflows.mkdir(parents=True)
            (workflows / "c.yml").write_text(
                "on: pull_request\njobs:\n  call:\n"
                "    uses: ./.github/workflows/callee.yml\n",
                encoding="utf-8",
            )
            # The check a reusable call reports is `<caller> / <callee job>`.
            self.assertEqual(workflows_producing(Path(tmp), ["call / macos"]),
                             {".github/workflows/c.yml": {"call / macos"}})
            self.assertEqual(workflows_producing(Path(tmp), ["other / macos"]), {})

    def test_job_shapes_that_rename_a_check(self) -> None:
        matrix = {"strategy": {"matrix": {"v": ["1", "2"]}}}
        self.assertTrue(_job_produces("build", matrix, "build (1, 2)"))
        self.assertFalse(_job_produces("build", {"name": "x", **matrix}, "build (1, 2)"))
        self.assertTrue(_job_produces("g", {"name": {"a": "b"}}, "macos"))
        self.assertTrue(_job_produces("g", {"name": ["macos"]}, "macos"))
        self.assertFalse(_job_produces("g", {"name": "other"}, "macos"))

    def test_reviewed_computed_names_still_exist_and_are_dynamic(self) -> None:
        for path, key in sorted(REVIEWED_COMPUTED_NAMES):
            with self.subTest(job=f"{path}:{key}"):
                workflow = _load((REPO_ROOT / path).read_text(encoding="utf-8"))
                job = workflow["jobs"][key]
                self.assertIn("${{", job["name"])
                self.assertIsInstance(job["strategy"]["matrix"], str)

    def test_version_gate_keeps_its_edited_exception_only(self) -> None:
        workflow = _load("on:\n  pull_request:\n    types: [edited, labeled]\n")
        self.assertEqual(
            forbidden_pull_request_types(".github/workflows/version-skill-check.yml", workflow),
            {"labeled"},
        )


class VellumProductSmokeTests(unittest.TestCase):
    NATIVE_RUNNERS = {
        "windows-x64": {"runner": "windows-latest", "vs-arch": "x64"},
        "windows-arm64": {"runner": "windows-11-arm", "vs-arch": "ARM64"},
        "linux-x64": {"runner": "ubuntu-24.04"},
        "linux-arm64": {"runner": "ubuntu-24.04-arm"},
    }

    def read_smoke_workflow(self) -> dict:
        path = REPO_ROOT / ".github/workflows/vellum-product-smoke.yml"
        return _load(path.read_text(encoding="utf-8"))

    def assert_smoke_workflow_wiring(self, workflow: dict) -> None:
        self.assertEqual(workflow["concurrency"], {
            "group": "vellum-product-smoke-${{ github.ref }}-${{ inputs.platform }}",
            "cancel-in-progress": "false",
        })
        smoke = workflow["jobs"]["smoke"]
        self.assertEqual(smoke["strategy"]["matrix"],
                         "${{ fromJSON(needs.select-platform.outputs.matrix) }}")
        self.assertEqual(smoke["needs"], "select-platform")
        self.assertEqual(smoke["runs-on"], "${{ matrix.runner }}")
        self.assertEqual(smoke["env"]["SMOKE_PLATFORM"], "${{ matrix.platform }}")
        self.assertEqual(set(workflow["jobs"]), {"select-platform", "smoke"})
        self.assertEqual(set(workflow["on"]), {"workflow_dispatch"})
        inputs = workflow["on"]["workflow_dispatch"]["inputs"]
        self.assertEqual(set(inputs), {"platform"})
        choice = inputs["platform"]
        self.assertEqual(choice["type"], "choice")
        self.assertEqual(choice["required"], "true")
        self.assertNotIn("default", choice)
        self.assertEqual(choice["options"], list(self.NATIVE_RUNNERS))

        selector = workflow["jobs"]["select-platform"]
        self.assertEqual(selector["runs-on"], "ubuntu-24.04")
        self.assertNotIn("continue-on-error", selector)
        self.assertNotIn("if", selector)
        self.assertNotIn("if", smoke)
        self.assertNotIn("continue-on-error", smoke)
        self.assertEqual(selector["outputs"], {"matrix": "${{ steps.matrix.outputs.matrix }}"})
        checkout = {
            "uses": "actions/checkout@v7.0.1",
            "with": {"persist-credentials": "false"},
        }
        self.assertEqual(selector["steps"], [checkout, {
            "name": "Resolve the selected smoke platform",
            "id": "matrix",
            "shell": "bash",
            "env": {"PLATFORM": "${{ inputs.platform }}"},
            "run": "python3 tools/ci/vellum_product_smoke.py select-platform",
        }])
        self.assertEqual(smoke["steps"][0], checkout)
        self.assertEqual(smoke["steps"][1], {
            "uses": "actions/setup-python@v7.1.0",
            "with": {"python-version": "3.13"},
        })
        self.assertEqual(smoke["steps"][2], {
            "name": "Check Vellum configure prerequisites",
            "shell": "bash",
            "run": 'python3 tools/ci/vellum_product_smoke.py preflight "$SMOKE_PLATFORM"',
        })
        self.assertEqual([step["name"] for step in smoke["steps"][3:]], [
            "Install Linux build and capture dependencies",
            "Bootstrap dependencies",
            "Fetch pinned Skia and Dawn",
            "Configure Pulp with Vellum UI",
            "Build PulpTone CLAP and its probes",
            "Check PulpTone CLAP audio and editor",
            "Check GPU audio when hardware is available",
            "Upload smoke evidence",
        ])

    def test_workflow_selector_and_preflight_wiring(self) -> None:
        self.assert_smoke_workflow_wiring(self.read_smoke_workflow())

    def test_inert_yaml_command_changes_are_rejected_as_data(self) -> None:
        with mock.patch.object(subprocess, "Popen") as spawn:
            self.assert_smoke_workflow_wiring(self.read_smoke_workflow())
            for job, step_index in (("select-platform", 1), ("smoke", 2)):
                with self.subTest(job=job):
                    workflow = self.read_smoke_workflow()
                    step = workflow["jobs"][job]["steps"][step_index]
                    step["run"] += " extra-argument"
                    with self.assertRaisesRegex(AssertionError, "extra-argument"):
                        self.assert_smoke_workflow_wiring(workflow)
            workflow = self.read_smoke_workflow()
            steps = workflow["jobs"]["smoke"]["steps"]
            steps[2], steps[3] = steps[3], steps[2]
            with self.assertRaises(AssertionError):
                self.assert_smoke_workflow_wiring(workflow)
            spawn.assert_not_called()

    def test_dispatch_resolves_one_native_hosted_leg(self) -> None:
        expected = self.NATIVE_RUNNERS
        for platform in (*expected, None, "", "all", "macos-arm64", "WINDOWS-X64",
                         "linux-x64 ", "linux-x64\nwindows-x64"):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as tmp:
                output = Path(tmp) / "output"
                output.touch()
                env = dict(os.environ, GITHUB_OUTPUT=str(output))
                env.pop("PLATFORM", None)
                if platform is not None:
                    env["PLATFORM"] = platform
                result = subprocess.run(
                    [sys.executable, REPO_ROOT / "tools/ci/vellum_product_smoke.py", "select-platform"],
                    env=env, capture_output=True, encoding="utf-8",
                )
                emitted = output.read_text(encoding="utf-8").splitlines()
                if platform in expected:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(len(emitted), 1, emitted)
                    key, matrix = emitted[0].split("=", 1)
                    self.assertEqual(key, "matrix")
                    self.assertEqual(json.loads(matrix), {
                        "include": [{"platform": platform, **expected[platform]}],
                    })
                else:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("Unsupported or missing smoke platform", result.stderr)
                    self.assertEqual(emitted, [])

    def test_workflow_keeps_product_and_hardware_checks_separate(self) -> None:
        path = REPO_ROOT / ".github/workflows/vellum-product-smoke.yml"
        job = _load(path.read_text(encoding="utf-8"))["jobs"]["smoke"]
        steps = {step["name"]: step for step in job["steps"] if "name" in step}
        configure_step = steps["Configure Pulp with Vellum UI"]
        self.assertEqual(configure_step["env"]["VS_ARCH"], "${{ matrix.vs-arch }}")
        configure = configure_step["run"]
        self.assertIn("-DPULP_UI_FROM_VELLUM_IN_TREE=ON", configure)
        self.assertIn("-DPULP_EDITOR_AUTOMATION_EXTENSION=ON", configure)
        self.assertIn("-DPULP_ENABLE_GPU=ON", configure)
        self.assertIn("-DPULP_BUILD_VELLUM_PRODUCT_SMOKE=ON", configure)
        build = steps["Build PulpTone CLAP and its probes"]
        self.assertEqual(build["id"], "build")
        self.assertIn("--target PulpTone_CLAP pulp-tone-editor-probe pulp-tone-clap-render-probe pulp-cli", build["run"])
        product = steps["Check PulpTone CLAP audio and editor"]
        self.assertEqual(product["run"],
                         'python3 tools/ci/vellum_product_smoke.py product "$SMOKE_BUILD" "$SMOKE_EVIDENCE"')
        self.assertNotIn("if", product)
        gpu = steps["Check GPU audio when hardware is available"]
        self.assertEqual(gpu["if"], "${{ !cancelled() && steps.build.outcome == 'success' }}")
        self.assertEqual(gpu["run"],
                         'python3 tools/ci/vellum_product_smoke.py gpu "$SMOKE_BUILD" "$SMOKE_EVIDENCE"')
        upload = steps["Upload smoke evidence"]
        self.assertEqual(upload["if"], "${{ !cancelled() }}")
        self.assertEqual(upload["with"]["name"], "vellum-product-smoke-${{ matrix.platform }}")
        self.assertEqual(upload["with"]["path"], "vellum-product-smoke-evidence/")
        self.assertEqual(job["env"]["SMOKE_EVIDENCE"], "vellum-product-smoke-evidence")
        self.assertEqual(job["env"]["SMOKE_BUILD"], "build-vellum-product-smoke")
        self.assertFalse(any("continue-on-error" in step for step in job["steps"]))

    def test_sdk_preflight_validates_lock_before_dependency_setup(self) -> None:
        current = json.loads((REPO_ROOT / "pulp.lock").read_text(encoding="utf-8"))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for script in ("tools/deps/pulp_lock.py", "tools/ci/vellum_product_smoke.py"):
                destination = root / script
                destination.parent.mkdir(parents=True)
                shutil.copyfile(REPO_ROOT / script, destination)
            lock_file = root / "pulp.lock"

            def run_preflight(platform: str) -> subprocess.CompletedProcess[str]:
                return subprocess.run(
                    [sys.executable, root / "tools/ci/vellum_product_smoke.py", "preflight", platform],
                    cwd=root,
                    capture_output=True, encoding="utf-8",
                )

            for entry in (True, "placeholder", {"url": "https://example.test/linux.tar.gz"},
                          {"unrelated": "value"}):
                with self.subTest(entry=entry):
                    lock = copy.deepcopy(current)
                    lock["vellum"].setdefault("sdk", {})["linux-x64"] = entry
                    lock_file.write_text(json.dumps(lock), encoding="utf-8")
                    result = run_preflight("linux-x64")
                    self.assertEqual(result.returncode, 1, result)
                    self.assertIn("pulp.lock: ", result.stdout)
                    self.assertNotIn("pulp.lock: valid", result.stdout)
                    self.assertNotIn("configure blocked", result.stderr)

            for platform in product_smoke.PLATFORMS:
                with self.subTest(platform=platform):
                    lock = copy.deepcopy(current)
                    lock["vellum"].get("sdk", {}).pop(platform, None)
                    lock_file.write_text(json.dumps(lock), encoding="utf-8")
                    result = run_preflight(platform)
                    self.assertEqual(result.returncode, 1, result)
                    self.assertIn("pulp.lock: valid", result.stdout)
                    self.assertIn(f"{platform}: configure blocked.", result.stderr)

            platform = "linux-x64"
            if current["schema"] == "pulp.lock.v1":
                shutil.copyfile(REPO_ROOT / "pulp.lock", lock_file)
                # V1 cannot express a Linux SDK pin. Stub the SDK check after the real validator.
                with (mock.patch.object(product_smoke, "ROOT", root),
                      mock.patch.object(product_smoke, "require_sdk") as require_sdk,
                      mock.patch.object(sys, "argv", ["vellum_product_smoke.py", "preflight", platform])):
                    self.assertEqual(product_smoke.main(), 0)
                    require_sdk.assert_called_once_with(current, platform)
            else:
                self.assertEqual(current["schema"], "pulp.lock.v2")
                lock = copy.deepcopy(current)
                sdk = lock["vellum"]["sdk"]
                sdk[platform] = {**sdk["darwin-arm64"],
                                 "url": f"https://example.test/vellum-sdk-{platform}.tar.gz"}
                lock_file.write_text(json.dumps(lock), encoding="utf-8")

                result = run_preflight(platform)
                self.assertEqual(result.returncode, 0, result)
                self.assertIn("pulp.lock: valid", result.stdout)

    def setUp(self) -> None:
        self.metrics = {
            "schema": "pulp.audio.summarize.v1", "sample_rate": 48000,
            "frames": product_smoke.FRAMES, "num_channels": 2,
            "channels": [dict(peak=0.2, nan_samples=0, inf_samples=0) for _ in range(2)],
        }
        self.probe = {
            "schema": "pulp.gpu-probe-result.v1",
            "recipe_id": product_smoke.STFT_RECIPE,
            "verdict": "pass",
            "adapter": {"class": "hardware", "status": "authentic", "name": "A test GPU"},
            "numeric_sample_count": 1024,
            "passes": [
                dict(sequence=0, name="prepare", verdict="pass", work_completed=True,
                     code="stft_hardware_adapter_prepared"),
                dict(sequence=1, name="forward", verdict="pass", work_completed=True,
                     code="stft_forward_completed"),
                dict(sequence=2, name="magnitude", verdict="pass", work_completed=True,
                     code="stft_magnitude_finite_nonzero"),
                dict(sequence=3, name="oracle", verdict="pass", work_completed=True,
                     code="cpu_fft_oracle_match", expected=0.0, observed=0.001,
                     absolute_error=0.001),
            ],
        }

    def test_audio_requires_finite_nonsilent_stereo_and_a_silent_control(self) -> None:
        product_smoke.check_audio(self.metrics, with_note=True)
        for field, invalid in (("peak", 0), ("peak", float("nan")), ("peak", float("inf")),
                               ("nan_samples", 1), ("inf_samples", 1)):
            with self.subTest(field=field, invalid=invalid):
                metrics = copy.deepcopy(self.metrics)
                # Both output channels must satisfy the audio contract.
                metrics["channels"][1][field] = invalid
                with self.assertRaises(ValueError):
                    product_smoke.check_audio(metrics, with_note=True)
        with self.assertRaisesRegex(ValueError, "without a MIDI note"):
            product_smoke.check_audio(self.metrics, with_note=False)
        for channel in self.metrics["channels"]:
            channel["peak"] = 0
        product_smoke.check_audio(self.metrics, with_note=False)

    def test_editor_pixel_judge_rejects_a_blank_frame(self) -> None:
        def chunk(kind: bytes, data: bytes) -> bytes:
            return (struct.pack(">I", len(data)) + kind + data +
                    struct.pack(">I", zlib.crc32(kind + data)))

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "editor.png"
            for blank in (False, True):
                rows = b"".join(
                    b"\0" + b"".join(bytes((0 if blank else col * 16, 0, 0)) for col in range(16))
                    for _ in range(16)
                )
                path.write_bytes(
                    b"\x89PNG\r\n\x1a\n" +
                    chunk(b"IHDR", struct.pack(">IIBBBBB", 16, 16, 8, 2, 0, 0, 0)) +
                    chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")
                )
                result = subprocess.run(
                    [sys.executable, product_smoke.PNG_JUDGE, path], capture_output=True
                )
                self.assertEqual(result.returncode, int(blank), result.stderr.decode())

    @staticmethod
    def float_wav(left: float, right: float, *, frames: int = 24000,
                  channels: int = 2, format_tag: int = 3) -> bytes:
        # The CLAP probe writes Float32 with the canonical mono/stereo header.
        fmt = struct.pack("<HHIIHH", format_tag, channels, 48000, 48000 * channels * 4,
                          channels * 4, 32)
        samples = struct.pack("<" + "f" * channels, *(left, right)[:channels]) * frames
        body = b"WAVE" + b"".join(
            kind + struct.pack("<I", len(data)) + data
            for kind, data in ((b"fmt ", fmt), (b"data", samples))
        )
        return b"RIFF" + struct.pack("<I", len(body)) + body

    def test_product_checks_the_rendered_wav_independently_of_metrics(self) -> None:
        tone, silence = self.float_wav(0.2, -0.2), self.float_wav(0, 0)
        controls = (
            ("truncated data", tone[:-4], silence),
            ("trailing data", tone + bytes(1), silence),
            ("wrong RIFF extent", tone[:4] + struct.pack("<I", len(tone)) + tone[8:], silence),
            ("wrong data extent", tone[:40] + struct.pack("<I", 192008) + tone[44:], silence),
            ("integer format tag", self.float_wav(0.2, -0.2, format_tag=1), silence),
            ("invalid WAV", b"audio", silence),
            ("wrong frame count", self.float_wav(0.2, -0.2, frames=23999), silence),
            ("wrong channel count", self.float_wav(0.2, 0, channels=1), silence),
            ("nonfinite sample", self.float_wav(0.2, float("nan")), silence),
            ("silent note channel", self.float_wav(0.2, 0), silence),
            ("no-note signal", tone, self.float_wav(0, -0.2)),
        )
        quiet_metrics = copy.deepcopy(self.metrics)
        for channel in quiet_metrics["channels"]:
            channel["peak"] = 0
        with tempfile.TemporaryDirectory() as tmp:
            evidence = Path(tmp)
            (evidence / "note.json").write_text(json.dumps(self.metrics), encoding="utf-8")
            (evidence / "no-note.json").write_text(json.dumps(quiet_metrics), encoding="utf-8")
            with (mock.patch.object(product_smoke, "target_paths", return_value=(evidence,) * 4),
                  mock.patch.object(product_smoke.subprocess, "run"),
                  mock.patch.object(product_smoke, "summary")):
                (evidence / "note.wav").write_bytes(tone)
                (evidence / "no-note.wav").write_bytes(silence)
                product_smoke.check_product(evidence, evidence)
                for label, note_wav, no_note_wav in controls:
                    with self.subTest(defect=label):
                        (evidence / "note.wav").write_bytes(note_wav)
                        (evidence / "no-note.wav").write_bytes(no_note_wav)
                        with self.assertRaisesRegex(ValueError, r"\.wav:"):
                            product_smoke.check_product(evidence, evidence)

    def test_editor_child_omits_ci_without_mutating_other_environments(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            evidence = Path(tmp)
            clap, editor, render, cli = (evidence / name for name in
                                         ("PulpTone.clap", "editor", "render", "pulp-cli"))
            (evidence / "note.wav").write_bytes(self.float_wav(0.2, -0.2))
            (evidence / "no-note.wav").write_bytes(self.float_wav(0, 0))
            child_env = {"PATH": "fixture-path", "DISPLAY": ":42"}
            with (mock.patch.dict(product_smoke.os.environ, {**child_env, "CI": "true"},
                                  clear=True),
                  mock.patch.object(product_smoke, "target_paths",
                                    return_value=(clap, editor, render, cli)),
                  mock.patch.object(product_smoke, "load_json"),
                  mock.patch.object(product_smoke, "check_audio"),
                  mock.patch.object(product_smoke, "summary"),
                  mock.patch.object(product_smoke.subprocess, "run") as run):
                product_smoke.check_product(evidence, evidence)
                audio_note, audio_no_note, capture, judge = run.call_args_list
                self.assertIn(editor, capture.args[0])
                self.assertEqual(capture.kwargs["env"], child_env)
                self.assertEqual(product_smoke.os.environ["CI"], "true")
                for child in (audio_note, audio_no_note, judge):
                    self.assertNotIn("env", child.kwargs)

    def test_smoke_targets_are_guarded_by_a_default_off_option(self) -> None:
        cmake = (REPO_ROOT / "examples/pulp-tone/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertRegex(cmake, r'option\(PULP_BUILD_VELLUM_PRODUCT_SMOKE\s+"[^"]+"\s+OFF\)')
        scope = cmake.split("if(PULP_BUILD_VELLUM_PRODUCT_SMOKE)\n", 1)[1]
        scope, validations = scope.split("# ── Validation Tests", 1)
        for text in ("TARGET PulpTone_CLAP", "TARGET pulp-cli", "pulp-tone-smoke-",
                     "pulp-tone-clap-render-probe", "pulp-tone-editor-probe"):
            self.assertIn(text, scope)
            self.assertNotIn(text, validations)

    def software_probe(self, name: str) -> dict:
        probe = copy.deepcopy(self.probe)
        probe.update(verdict="unverified", adapter=dict(status="authentic", name=name,
                                                       **{"class": "software"}))
        probe["passes"][0].update(verdict="unverified", code="stft_adapter_unverified")
        return probe

    def test_hardware_probe_passes_and_software_numerics_are_unmeasured(self) -> None:
        self.assertIn("4/4", product_smoke.check_gpu_probe(self.probe, 0))
        for name in ("Microsoft WARP", "llvmpipe (LLVM 18)"):
            with self.subTest(name=name):
                result = product_smoke.check_gpu_probe(self.software_probe(name), 2)
                self.assertIn("SKIP (UNMEASURED)", result)

    def test_stft_receipts_enforce_the_recipe_oracle_tolerance(self) -> None:
        rounded_max = 0.030000001192092896
        receipt_max = 0.030000002
        maximum_failure = "STFT receipt maximum .*recipe tolerance"
        for receipt, returncode, verdict in (
            (self.probe, 0, "4/4"),
            (self.software_probe("llvmpipe"), 2, "SKIP (UNMEASURED)"),
        ):
            for bins, aggregate, failure in (
                ([(2.0, 2.8e-6)], 2.8e-6, None),
                ([(2.0, 0.03)], 0.03, None),
                # The rounded bin can exceed the tolerance at the stored expected 2.0.
                ([(2.0, rounded_max)], 0.0300000011, None),
                ([(2.0, rounded_max)], receipt_max, maximum_failure),
                # Only the bin with expected 3.0 can admit the original maximum.
                ([(2.0, rounded_max), (3.0, rounded_max)], receipt_max, None),
                ([(3.0, rounded_max), (2.0, rounded_max)], receipt_max, None),
                ([(2.0, rounded_max), (3.0, 0.02)], receipt_max, maximum_failure),
                ([(2.0, 0.030000003054738045)], 0.030000003054738045, "STFT.*tolerance"),
                ([(2.0, 2.80000017482962e-6)], 2.8e-6, "STFT.*disagrees"),
                ([(2.0, 0.030001)], 0.030001, "STFT.*tolerance"),
                ([(2.0, 1.0)], 1.0, "STFT.*tolerance"),
            ):
                with self.subTest(returncode=returncode, bins=bins, aggregate=aggregate):
                    receipt["tolerance"] = {"absolute": 0.01, "relative": 0.01}
                    receipt["passes"][-1].update(observed=aggregate, absolute_error=aggregate)

                    def emit_probe(args, *, stdout, env):
                        stdout.write(json.dumps(receipt).encode())
                        payload = Path(args[args.index("--artifacts") + 1])
                        payload.mkdir()
                        expected, errors = zip(*bins)
                        padding = (0.0,) * (1024 - len(bins))
                        for name, values in (
                            ("expected-magnitude.f32", expected),
                            ("observed-magnitude.f32", tuple(value + error for value, error in bins)),
                            ("absolute-error.f32", errors),
                        ):
                            (payload / name).write_bytes(struct.pack("<1024f", *(values + padding)))
                        return subprocess.CompletedProcess(args, returncode)

                    with (tempfile.TemporaryDirectory() as tmp,
                          mock.patch.object(product_smoke.subprocess, "run", side_effect=emit_probe)):
                        destination = Path(tmp) / "probe"
                        if failure:
                            with self.assertRaisesRegex(ValueError, failure):
                                product_smoke.run_gpu_probe(Path("pulp"), destination)
                        else:
                            self.assertIn(verdict, product_smoke.run_gpu_probe(Path("pulp"), destination))

    def test_stft_artifacts_agree_with_completed_magnitude_receipt(self) -> None:
        count = 1024
        # Mirror the magnitudes of a real-input spectrum and round the complex
        # components before computing the double magnitude and oracle error.
        half_spectrum = tuple(
            (1.25 + (index % 13) / 2, 0.0 if index in (0, 512) else (index % 23) / 4)
            for index in range(count // 2 + 1)
        )
        spectrum = half_spectrum + tuple((real, -imaginary)
                                         for real, imaginary in half_spectrum[-2:0:-1])
        reference = tuple(math.hypot(real, imaginary) for real, imaginary in spectrum)
        observed = tuple(math.hypot(struct.unpack("<f", struct.pack("<f", real + 1.7e-6))[0],
                                    imaginary) for real, imaginary in spectrum)
        errors = tuple(abs(a - b) for a, b in zip(observed, reference))
        zeros = (0.0,) * count

        for label, expected_bins, observed_bins, error_bins, rejection in (
            ("producer-shaped", reference, observed, errors, None),
            ("all zero", zeros, zeros, zeros, "contradict the finite, nonzero receipt"),
            ("inconsistent per-bin errors", reference, observed, zeros, "disagrees with its magnitudes"),
            ("nonfinite magnitude", reference, (math.inf, *observed[1:]), errors,
             "invalid observed magnitude"),
        ):
            with self.subTest(label=label), tempfile.TemporaryDirectory() as tmp:
                receipt = copy.deepcopy(self.probe)
                receipt["tolerance"] = {"absolute": 0.01, "relative": 0.01}
                aggregate = max(error_bins)
                receipt["passes"][-1].update(observed=aggregate, absolute_error=aggregate)

                def emit_probe(args, *, stdout, env):
                    stdout.write(json.dumps(receipt).encode())
                    payload = Path(args[args.index("--artifacts") + 1])
                    payload.mkdir()
                    for name, bins in (
                        ("expected-magnitude.f32", expected_bins),
                        ("observed-magnitude.f32", observed_bins),
                        ("absolute-error.f32", error_bins),
                    ):
                        (payload / name).write_bytes(struct.pack("<1024f", *bins))
                    return subprocess.CompletedProcess(args, 0)

                with mock.patch.object(product_smoke.subprocess, "run", side_effect=emit_probe):
                    destination = Path(tmp) / "probe"
                    if rejection:
                        with self.assertRaisesRegex(ValueError, rejection):
                            product_smoke.run_gpu_probe(Path("pulp"), destination)
                    else:
                        self.assertIn("4/4", product_smoke.run_gpu_probe(Path("pulp"), destination))

    def test_stft_error_uses_asymmetric_float32_rounding_intervals(self) -> None:
        midpoint = 1.0 + 2.0 ** -24
        expected_exact = 1.0 - 2.0 ** -26
        observed_exact = math.nextafter(1.0 + 2.0 ** -25, math.inf)
        cases = (
            ("independent rounding", expected_exact, observed_exact, observed_exact - expected_exact, None),
            ("largest difference", 1.0 - 2.0 ** -25, midpoint, 3.0 * 2.0 ** -25, None),
            ("impossible difference", 1.0, 1.0, 2.0 ** -23, "disagrees with its magnitudes"),
            ("adjacent bins", 1.0, 1.0 + 2.0 ** -23, 0.0, "disagrees with its magnitudes"),
        )
        for receipt, returncode, verdict in (
            (self.probe, 0, "4/4"),
            (self.software_probe("llvmpipe"), 2, "SKIP (UNMEASURED)"),
        ):
            for label, expected, observed, error, rejection in cases:
                with self.subTest(verdict=verdict, case=label), tempfile.TemporaryDirectory() as tmp:
                    receipt["tolerance"] = product_smoke.STFT_TOLERANCE
                    receipt["passes"][-1].update(observed=error, absolute_error=error)

                    def emit_probe(args, *, stdout, env):
                        stdout.write(json.dumps(receipt).encode())
                        payload = Path(args[args.index("--artifacts") + 1])
                        payload.mkdir()
                        for name, value in (
                            ("expected-magnitude.f32", expected),
                            ("observed-magnitude.f32", observed),
                            ("absolute-error.f32", error),
                        ):
                            (payload / name).write_bytes(struct.pack("<f", value) * 1024)
                        return subprocess.CompletedProcess(args, returncode)

                    with mock.patch.object(product_smoke.subprocess, "run", side_effect=emit_probe):
                        destination = Path(tmp) / "probe"
                        if rejection:
                            with self.assertRaisesRegex(ValueError, rejection):
                                product_smoke.run_gpu_probe(Path("pulp"), destination)
                        else:
                            self.assertIn(verdict, product_smoke.run_gpu_probe(Path("pulp"), destination))

    def test_stft_receipt_maximum_agrees_with_bin_error_intervals(self) -> None:
        upper = 3.0 * 2.0 ** -25
        above_upper = upper + 2.0 ** -49
        lower = 2.0 ** -52
        below_lower = lower - 2.0 ** -78
        same = (1.0, 1.0, upper)
        adjacent = (1.0, 1.0 + 2.0 ** -23, lower)
        minimum_failure = "receipt maximum is below the minimum feasible per-bin error"
        cases = (
            ("exact upper bound", (same,), upper, None),
            ("exact lower bound", (adjacent,), lower, None),
            ("above upper bound", (same,), above_upper, "receipt maximum .*magnitudes"),
            ("below lower bound", (adjacent,), below_lower, minimum_failure),
            ("one tied bin admits maximum", (same, (2.0, 2.0, upper)), above_upper, None),
            ("another tied bin needs a larger error", ((2.0, 2.0, lower), adjacent),
             below_lower, minimum_failure),
        )
        for receipt, returncode, verdict in (
            (copy.deepcopy(self.probe), 0, "4/4"),
            (self.software_probe("llvmpipe"), 2, "SKIP (UNMEASURED)"),
        ):
            receipt["tolerance"] = product_smoke.STFT_TOLERANCE
            for label, bins, aggregate, rejection in cases:
                with self.subTest(verdict=verdict, case=label), tempfile.TemporaryDirectory() as tmp:
                    receipt["passes"][-1].update(observed=aggregate, absolute_error=aggregate)

                    def emit_probe(args, *, stdout, env):
                        stdout.write(json.dumps(receipt).encode())
                        payload = Path(args[args.index("--artifacts") + 1])
                        payload.mkdir()
                        for name, values in zip(
                            ("expected-magnitude.f32", "observed-magnitude.f32", "absolute-error.f32"),
                            zip(*bins),
                        ):
                            values += (values[0],) * (1024 - len(values))
                            (payload / name).write_bytes(struct.pack("<1024f", *values))
                        return subprocess.CompletedProcess(args, returncode)

                    with mock.patch.object(product_smoke.subprocess, "run", side_effect=emit_probe):
                        destination = Path(tmp) / "probe"
                        if rejection:
                            with self.assertRaisesRegex(ValueError, rejection):
                                product_smoke.run_gpu_probe(Path("pulp"), destination)
                        else:
                            self.assertIn(verdict, product_smoke.run_gpu_probe(Path("pulp"), destination))

    def test_hardware_ctest_requires_gpu_convolver_delivery(self) -> None:
        with (mock.patch.object(product_smoke, "target_paths", return_value=(Path("pulp"),) * 4),
              mock.patch.object(product_smoke, "run_gpu_probe", return_value="Hardware STFT"),
              mock.patch.object(product_smoke, "check_gpu_tests"),
              mock.patch.object(product_smoke, "summary"),
              mock.patch.object(product_smoke.subprocess, "run") as run):
            product_smoke.check_gpu(Path("build"), Path("evidence"))
        ctest = run.call_args_list[-1]
        self.assertEqual(ctest.args[0][0], "ctest")
        self.assertIn("GpuConvolver matches direct convolution", ctest.args[0][-1])
        self.assertEqual(ctest.kwargs["env"].get("PULP_SMOKE_REQUIRE_HARDWARE_CONVOLVER"), "1")

    def test_gpu_rejects_malformed_or_contradictory_execution_receipts(self) -> None:
        controls = (
            ("duplicate", lambda r: r.update(passes=[r["passes"][0]] * 4)),
            ("reordered", lambda r: r["passes"].reverse()),
            ("wrong stage name", lambda r: r["passes"][2].update(name="oracle")),
            ("wrong stage ID", lambda r: r["passes"][0].update(sequence=False)),
            ("wrong code", lambda r: r["passes"][1].update(code="other")),
            ("partial work", lambda r: r["passes"][2].update(work_completed=False)),
            ("missing stage", lambda r: r["passes"].pop()),
            ("malformed stage", lambda r: r["passes"].__setitem__(0, None)),
            ("partial samples", lambda r: r.update(numeric_sample_count=512)),
            ("nonfinite oracle", lambda r: r["passes"][3].update(observed=float("nan"))),
            ("contradictory oracle", lambda r: r["passes"][3].update(absolute_error=0.1)),
            ("unknown identity", lambda r: r["adapter"].update(status="unverified")),
        )
        for receipt, exit_code in ((self.probe, 0), (self.software_probe("llvmpipe"), 2)):
            for label, plant in controls:
                with self.subTest(exit_code=exit_code, defect=label):
                    probe = copy.deepcopy(receipt)
                    plant(probe)
                    with self.assertRaises(ValueError):
                        product_smoke.check_gpu_probe(probe, exit_code)
            with self.subTest(exit_code=exit_code, defect="wrong exit"):
                with self.assertRaises(ValueError):
                    product_smoke.check_gpu_probe(receipt, 2 - exit_code)

        for receipt, exit_code in ((self.probe, 0), (self.software_probe("llvmpipe"), 2)):
            receipt["adapter"].update({"class": "hardware", "name": "llvmpipe"})
            with self.assertRaises(ValueError):
                product_smoke.check_gpu_probe(receipt, exit_code)

    def test_gpu_failure_is_rejected_with_software_or_hardware(self) -> None:
        for receipt in (self.probe, self.software_probe("Microsoft WARP")):
            for stage, code in ((2, "stft_magnitude_invalid"), (3, "cpu_fft_oracle_mismatch")):
                probe = copy.deepcopy(receipt)
                probe["verdict"] = "fail"
                probe["passes"][stage].update(verdict="fail", code=code)
                for returncode in (1, 2):
                    with self.subTest(stage=stage, returncode=returncode):
                        with self.assertRaisesRegex(ValueError, "GPU audio STFT failed"):
                            product_smoke.check_gpu_probe(probe, returncode)

    def test_synthetic_software_receipt_without_work_fails(self) -> None:
        probe = self.software_probe("llvmpipe")
        for step in probe["passes"]:
            step.update(verdict="unverified", work_completed=False, code="stft_adapter_unverified")
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(probe, 2)

    def test_gpu_command_fails_when_probe_emits_no_receipt(self) -> None:
        stderr = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stderr(stderr):
            cli = Path(tmp) / "pulp-cli"
            with (mock.patch.object(sys, "argv", ["smoke", "gpu", tmp, tmp]),
                  mock.patch.object(product_smoke, "target_paths", return_value=(cli,) * 4),
                  mock.patch.object(product_smoke.subprocess, "run",
                                    return_value=subprocess.CompletedProcess([cli], 2))):
                self.assertEqual(product_smoke.main(), 1)
        self.assertIn("::error::Expecting value", stderr.getvalue())

    def test_ambiguous_initialization_failure_is_not_adapter_absence(self) -> None:
        # The producer emits this same receipt for failed adapter selection,
        # RequestDevice failure, and pipeline initialization failure.
        self.probe.update(adapter={"class": "unknown", "status": "unavailable"},
                          verdict="unavailable", numeric_sample_count=0)
        for step in self.probe["passes"]:
            step.update(verdict="unavailable", work_completed=False,
                        code="gpu_stft_adapter_unavailable",
                        expected=None, observed=None, absolute_error=None)
        with self.assertRaisesRegex(ValueError, "initialization.*absence"):
            product_smoke.check_gpu_probe(self.probe, 2)

    def test_gpu_provider_disabled_control_requires_typed_failure(self) -> None:
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(self.probe, 0, disabled=True)
        self.probe["verdict"] = "fail"
        for step, code in zip(self.probe["passes"], (
            "stft_window_mismatch", "stft_forward_failed",
            "stft_magnitude_invalid", "cpu_fft_oracle_mismatch",
        )):
            step.update(verdict="fail", work_completed=False, code=code)
        self.probe["passes"][3].update(observed=0.0, absolute_error=0.0)
        self.assertIn("0/4", product_smoke.check_gpu_probe(self.probe, 1, disabled=True))
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(self.probe, 2, disabled=True)
        self.probe["passes"][2]["verdict"] = "pass"
        with self.assertRaises(ValueError):
            product_smoke.check_gpu_probe(self.probe, 1, disabled=True)

    def test_ctest_receipt_rejects_a_skip_or_missing_test(self) -> None:
        cases = [f'<testcase name="{name}" status="run"/>' for name in product_smoke.GPU_TESTS]
        with tempfile.TemporaryDirectory() as tmp:
            junit = Path(tmp) / "ctest.xml"
            for entries, passes in (
                (cases, True), (cases[1:], False),
                ([cases[0][:-2] + "><skipped/></testcase>", *cases[1:]], False),
                ([cases[0][:-2] + "><failure/></testcase>", *cases[1:]], False),
            ):
                junit.write_text("<testsuite>" + "".join(entries) + "</testsuite>", encoding="utf-8")
                if passes:
                    product_smoke.check_gpu_tests(junit)
                else:
                    with self.assertRaises(ValueError):
                        product_smoke.check_gpu_tests(junit)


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
