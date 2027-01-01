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

import ast
import copy
import contextlib
import hashlib
import io
import json
import math
import os
import re
import shlex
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
from vellum_closure_test_support import PULP_APPLE_FLAGS, make_sdk
import x11_diagnosis

from required_check_machinery import CONTEXT_PRODUCERS, required_contexts
from test_gates_ci_coverage import CICoverageParityTests, GatesModeTests  # noqa: F401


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
# The version gate runs again on every edit.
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


# GitHub drops a queue entry whose checks do not report within 120 minutes, so a
# longer limit would never act there. A pull request's macOS build may need more.
MAX_QUEUE_JOB_MINUTES = 150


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


def queue_jobs(repo: Path, contexts: list[str]) -> dict[tuple[str, str], dict]:
    """Every merge-queue job a required context waits for: its producers, all they need, and the
    jobs of each workflow of this repository that one of them calls."""
    found: dict[tuple[str, str], dict] = {}
    for path, produced in workflows_producing(repo, contexts).items():
        workflow = _load((repo / path).read_text(encoding="utf-8"))
        if "merge_group" not in (workflow.get("on") or {}):
            continue
        waiting = [
            (path, key) for key, job in workflow["jobs"].items() if any(
                _job_produces(key, job, context, (path, key) not in REVIEWED_COMPUTED_NAMES)
                for context in produced)
        ]
        while waiting:
            where, key = waiting.pop()
            if (where, key) in found:
                continue
            job = _load((repo / where).read_text(encoding="utf-8"))["jobs"][key]
            found[where, key] = job
            needs = job.get("needs") or []
            waiting += [(where, need) for need in ([needs] if isinstance(needs, str) else needs)]
            called = _called_workflow(repo, job)
            if called:
                waiting += [(called, inner) for inner in _load((repo / called).read_text(encoding="utf-8"))["jobs"]]
    return found


def _called_workflow(repo: Path, job: dict) -> str | None:
    """The workflow file of this repository that a job calls; None when there is none to read."""
    called = str(job.get("uses", ""))
    return called[2:] if called.startswith("./") and (repo / called).is_file() else None


def _limit(step: dict) -> int:
    """A step's own limit in minutes, 0 when it has none that can be read here."""
    minutes = str(step.get("timeout-minutes", ""))
    return int(minutes) if minutes.isdigit() else 0


def _is_checkout(step: dict) -> bool:
    # GitHub finds a repository whatever the case of its name.
    return str(step.get("uses", "")).strip().lower().startswith("actions/checkout@")


def _may_be_full(step: dict) -> bool:
    """Whether a checkout may fetch the whole history. A depth that is not a plain number may."""
    # An input's name has no case for GitHub either; with two spellings, either may win.
    depths = [str(value) for name, value in (step.get("with") or {}).items() if name.lower() == "fetch-depth"]
    return not all(depth.isdigit() and int(depth) > 0 for depth in depths)


def _one_spelling(step: dict) -> bool:
    """Whether no input is written twice. GitHub takes two spellings for one input; which wins depends on order."""
    names = [str(name).lower() for name in step.get("with") or {}]
    return len(names) == len(set(names))


def _same_run(step: dict, *own: str) -> str:
    """What GitHub runs for this step, without its `own` keys: the action's owner and name and the
    names of its inputs have no case, its ref has. The loader reads each value as the text GitHub gets."""
    said = {key: value for key, value in step.items() if key not in own}
    action, at, ref = str(step.get("uses", "")).strip().partition("@")
    said["uses"] = action.lower() + at + ref
    for key, fold in (("with", str.lower), ("env", str)):
        said[key] = sorted([fold(str(name)), value] for name, value in (step.get(key) or {}).items())
    return json.dumps(said, sort_keys=True)


def retried_checkout(steps: list[dict], index: int) -> bool:
    """Whether this checkout is limited and the next step is its one identical, limited retry. Apart
    from the keys that make them a pair, both steps must say the same, `env` and `with` included."""
    step, again = steps[index], steps[index + 1] if index + 1 < len(steps) else {}
    return bool(
        _is_checkout(step) and "if" not in step and step.get("id") and str(step.get("continue-on-error")).lower() == "true"
        and _limit(step) and _limit(again) and "continue-on-error" not in again
        and again.get("if") == f"steps.{step['id']}.outcome != 'success'"
        and _one_spelling(step) and _same_run(again, "name", "if", "timeout-minutes")
        == _same_run(step, "name", "id", "continue-on-error", "timeout-minutes")
    )


def queue_limit_problems(repo: Path, contexts: list[str]) -> list[str]:
    """Jobs that could hold the merge queue: no time limit, or a full checkout that may hang."""
    problems = []
    for (path, key), job in sorted(queue_jobs(repo, contexts).items()):
        where = f"{path} job {key}"
        if "uses" in job:
            # A caller cannot set a limit; the jobs it calls are judged with their own.
            if _called_workflow(repo, job) is None:
                problems.append(f"{where}: the limits in {job['uses']} cannot be read here")
            continue
        limit = str(job.get("timeout-minutes", ""))
        if not (limit.isdigit() and 0 < int(limit) <= MAX_QUEUE_JOB_MINUTES):
            problems.append(f"{where}: needs timeout-minutes from 1 to {MAX_QUEUE_JOB_MINUTES}")
        steps = job.get("steps") or []
        if any("timeout-minutes" in step and not _limit(step) for step in steps):
            problems.append(f"{where}: a step's timeout-minutes must be a plain number above 0")
        together = sum(map(_limit, steps))
        if limit.isdigit() and 0 < int(limit) <= together:
            problems.append(f"{where}: its limit of {limit} minutes ends steps that may take {together} together")
        retries = {index + 1 for index in range(len(steps)) if retried_checkout(steps, index)}
        for index, step in enumerate(steps):
            if (_is_checkout(step) and _may_be_full(step)
                    and index not in retries and index + 1 not in retries):
                problems.append(f"{where}: its full checkout needs a time limit and one identical retry")
    return problems


def edit_skip_problems(repo: Path, contexts: list[str]) -> list[str]:
    """Required checks that an edit of a pull request can skip or rename.

    The merge queue looks for the check in the newest run at the head, so such a run hides an
    earlier success, and an approved pull request cannot enter the queue."""
    problems = []
    for path, produced in workflows_producing(repo, contexts).items():
        workflow = _load((repo / path).read_text(encoding="utf-8"))
        events = workflow["on"] if isinstance(workflow["on"], dict) else {}
        types = [(events.get(event) or {}).get("types") or [] for event in ("pull_request", "pull_request_target")]
        if not any("edited" in listed for listed in types):
            continue
        jobs = workflow["jobs"]
        waiting = []
        for key, job in jobs.items():
            if any(_job_produces(key, job, context) for context in produced):
                waiting.append(key)
                if "${{" in str(job.get("name", "")):
                    problems.append(f"{path} job {key}: its required name must not depend on the event")
        seen: set[str] = set()
        while waiting:
            key = waiting.pop()
            if key in seen:
                continue
            seen.add(key)
            needs = jobs[key].get("needs") or []
            needs = [needs] if isinstance(needs, str) else needs
            waiting += needs
            # A job for the queue alone is skipped on every pull request event, so an edit hides nothing.
            if jobs[key].get("if", "always()" if not needs else "") not in ("always()", "github.event_name == 'merge_group'"):
                problems.append(f"{path} job {key}: an edit may skip it; leave out its `if`, or use always()")
    return problems


class QueueJobLimitTests(unittest.TestCase):
    """Without a limit, a hung job reports nothing until GitHub ends it or the queue drops the entry."""

    CHECKOUT = (
        "      - {id: checkout, continue-on-error: true, timeout-minutes: 5,\n"
        "         uses: actions/checkout@v7, with: {fetch-depth: 0}}\n"
    )
    AGAIN = (
        "      - {if: \"steps.checkout.outcome != 'success'\", timeout-minutes: 5,\n"
        "         uses: actions/checkout@v7, with: {fetch-depth: 0}}\n"
    )

    def problems(self, jobs: str, on: str = "merge_group", **called: str) -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            workflows = Path(tmp) / ".github" / "workflows"
            workflows.mkdir(parents=True)
            (workflows / "gate.yml").write_text(f"on: [{on}]\njobs:\n{jobs}", encoding="utf-8")
            for name, inner in called.items():
                (workflows / f"{name}.yml").write_text(f"on: [workflow_call]\njobs:\n{inner}", encoding="utf-8")
            return queue_limit_problems(Path(tmp), ["gate"])

    def test_every_queue_job_behind_a_required_context_is_limited(self) -> None:
        contexts = required_contexts(REPO_ROOT)
        jobs = queue_jobs(REPO_ROOT, contexts)
        self.assertIn((".github/workflows/vellum-trusted-gate.yml", "trusted-merge-group"), jobs)
        self.assertIn((".github/workflows/version-skill-check.yml", "exclusive-selftests"), jobs)
        self.assertEqual(queue_limit_problems(REPO_ROOT, contexts), [])

    def test_a_missing_or_useless_limit_is_found(self) -> None:
        for limit in ("", "    timeout-minutes: 0\n", "    timeout-minutes: 360\n",
                      "    timeout-minutes: ${{ vars.X }}\n"):
            with self.subTest(limit=limit):
                self.assertEqual(len(self.problems("  gate:\n    runs-on: x\n" + limit)), 1)
        self.assertEqual(self.problems("  gate:\n    runs-on: x\n    timeout-minutes: 5\n"), [])

    def test_a_job_the_gate_needs_counts_and_an_unrelated_one_does_not(self) -> None:
        gate = "  gate: {needs: middle, timeout-minutes: 5}\n  middle: {needs: [first], timeout-minutes: 5}\n"
        found = self.problems(gate + "  first: {runs-on: x}\n  other: {runs-on: x}\n")
        self.assertEqual(len(found), 1)
        self.assertIn("job first", found[0])

    def test_a_workflow_outside_the_queue_is_not_judged(self) -> None:
        self.assertEqual(self.problems("  gate:\n    runs-on: x\n", on="pull_request"), [])

    def test_a_job_outlasts_the_limits_of_its_steps(self) -> None:
        steps = "    steps:\n" + self.CHECKOUT + self.AGAIN
        found = self.problems("  gate:\n    timeout-minutes: 10\n" + steps)
        self.assertEqual(len(found), 1)
        self.assertIn("may take 10 together", found[0])
        self.assertEqual(self.problems("  gate:\n    timeout-minutes: 11\n" + steps), [])

    def test_a_full_checkout_needs_a_limit_and_an_identical_retry(self) -> None:
        head = "  gate:\n    timeout-minutes: 11\n    steps:\n"
        self.assertEqual(self.problems(head + self.CHECKOUT + self.AGAIN), [])
        same = "{env: {GIT_LFS_SKIP_SMUDGE: 1}, "
        self.assertEqual(self.problems(head + self.CHECKOUT.replace("{id:", same + "id:")
                                       + self.AGAIN.replace("{if:", same + "if:")), [])
        for said, again in (("actions/checkout@v7", "Actions/Checkout@v7"), ("fetch-depth: 0", "Fetch-Depth: '0'")):
            with self.subTest(again=again):
                self.assertEqual(self.problems(head + self.CHECKOUT + self.AGAIN.replace(said, again)), [])
        shallow = "      - {uses: actions/checkout@v7}\n"
        self.assertEqual(self.problems(head + shallow), [])
        for steps in (
            self.CHECKOUT,
            self.CHECKOUT + shallow,
            self.CHECKOUT.replace("continue-on-error: true, ", "") + self.AGAIN,
            self.CHECKOUT.replace("timeout-minutes: 5,", "") + self.AGAIN,
            self.CHECKOUT.replace("timeout-minutes: 5,", "timeout-minutes: 0,") + self.AGAIN,
            self.CHECKOUT + self.AGAIN.replace("timeout-minutes: 5,", ""),
            self.CHECKOUT + self.AGAIN.replace("timeout-minutes: 5,", "timeout-minutes: 0,"),
            self.CHECKOUT + self.AGAIN.replace("fetch-depth: 0", "fetch-depth: 0, ref: main"),
            self.CHECKOUT + self.AGAIN.replace("@v7", "@v6"),
            self.CHECKOUT + self.AGAIN.replace("timeout-minutes: 5,", "timeout-minutes: 5, continue-on-error: true,"),
            # Another Git environment makes it another checkout, on either side.
            self.CHECKOUT + self.AGAIN.replace("{if:", "{env: {GIT_CONFIG_COUNT: 1}, if:"),
            self.CHECKOUT.replace("{id:", "{env: {GIT_LFS_SKIP_SMUDGE: 1}, id:") + self.AGAIN,
            # GitHub hands over "true" and "1"; Python calls the two values equal.
            self.CHECKOUT.replace("{id:", "{env: {A: true}, id:") + self.AGAIN.replace("{if:", "{env: {A: 1}, if:"),
            self.CHECKOUT.replace("fetch-depth: 0", "fetch-depth: 0, lfs: true")
            + self.AGAIN.replace("fetch-depth: 0", "fetch-depth: 0, lfs: 1"),
            # One input, written twice: the order decides, and the two steps differ in it.
            self.CHECKOUT.replace("fetch-depth: 0", "fetch-depth: 0, ref: a, REF: b")
            + self.AGAIN.replace("fetch-depth: 0", "fetch-depth: 0, REF: b, ref: a"),
            # The names of environment variables and refs do have a case.
            self.CHECKOUT.replace("{id:", "{env: {A: 1}, id:") + self.AGAIN.replace("{if:", "{env: {a: 1}, if:"),
            self.CHECKOUT + self.AGAIN.replace("@v7", "@V7"),
            # A first checkout that may be skipped leaves the retry as the only try.
            self.CHECKOUT.replace("{id: checkout,", "{if: false, id: checkout,") + self.AGAIN,
            # A retry that belongs to no checkout, and one that follows another step.
            self.AGAIN,
            self.CHECKOUT + "      - {run: ls}\n" + self.AGAIN,
            self.CHECKOUT + self.AGAIN.replace("steps.checkout.", "steps.other."),
            # A second retry is a full checkout of its own.
            self.CHECKOUT + self.AGAIN + self.AGAIN,
            # A depth that cannot be read here may be the whole history.
            "      - {uses: actions/checkout@v7, with: {fetch-depth: \"${{ inputs.depth }}\"}}\n",
            "      - {uses: actions/checkout@v7, with: {fetch-depth: \"00\"}}\n",
            # GitHub reads the action's name and its inputs whatever their case.
            "      - {uses: Actions/Checkout@v7, with: {fetch-depth: 0}}\n",
            "      - {uses: actions/checkout@v7, with: {Fetch-Depth: 0}}\n",
            "      - {uses: actions/checkout@v7, with: {fetch-depth: 1, FETCH-DEPTH: 0}}\n",
        ):
            with self.subTest(steps=steps):
                self.assertTrue([p for p in self.problems(head + steps) if "its full checkout needs" in p])

    def test_a_step_limit_that_cannot_be_read_is_found(self) -> None:
        for minutes in ('"${{ inputs.minutes }}"', "0", "1.5"):
            with self.subTest(minutes=minutes):
                found = self.problems("  gate:\n    timeout-minutes: 11\n    steps:\n"
                                      f"      - {{run: ls, timeout-minutes: {minutes}}}\n")
                self.assertEqual(len(found), 1)
                self.assertIn("must be a plain number", found[0])

    def test_the_jobs_of_a_called_workflow_are_judged(self) -> None:
        call = "  gate: {needs: call, timeout-minutes: 5}\n  call: {uses: ./.github/workflows/called.yml}\n"
        inner = "  first: {uses: ./.github/workflows/deep.yml}\n  second: {timeout-minutes: 5}\n"
        self.assertEqual(self.problems(call, called=inner, deep="  last: {timeout-minutes: 5}\n"), [])
        found = self.problems(call, called=inner, deep="  last: {runs-on: x}\n")
        self.assertEqual(len(found), 1)
        self.assertIn(".github/workflows/deep.yml job last: needs timeout-minutes", found[0])

    def test_a_called_workflow_that_cannot_be_read_is_found(self) -> None:
        for called in ("./.github/workflows/gone.yml", "owner/other/.github/workflows/x.yml@v1"):
            with self.subTest(called=called):
                found = self.problems(f"  gate: {{needs: call, timeout-minutes: 5}}\n  call: {{uses: {called}}}\n")
                self.assertEqual(len(found), 1)
                self.assertIn("cannot be read here", found[0])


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

    def test_an_edit_runs_every_required_check_again(self) -> None:
        contexts = required_contexts(REPO_ROOT)
        self.assertEqual(edit_skip_problems(REPO_ROOT, contexts), [])
        # The version gate is judged, so an empty result is not an empty search.
        path = ".github/workflows/version-skill-check.yml"
        self.assertIn(path, workflows_producing(REPO_ROOT, contexts))
        self.assertIn("edited", _load((REPO_ROOT / path).read_text(encoding="utf-8"))["on"]["pull_request"]["types"])

    def test_a_required_check_that_an_edit_can_skip_is_found(self) -> None:
        def problems(jobs: str, on: str = "pull_request: {types: [opened, edited]}") -> list[str]:
            with tempfile.TemporaryDirectory() as tmp:
                workflows = Path(tmp) / ".github" / "workflows"
                workflows.mkdir(parents=True)
                (workflows / "gate.yml").write_text(f"on:\n  {on}\njobs:\n{jobs}", encoding="utf-8")
                return edit_skip_problems(Path(tmp), ["gate"])

        skip = "if: \"${{ github.event.action != 'edited' }}\""
        self.assertEqual(problems("  gate: {if: always(), needs: part}\n  part: {runs-on: x}\n"), [])
        self.assertEqual(problems("  gate: {runs-on: x}\n  other: {" + skip + "}\n"), [])
        for jobs in (
            "  gate: {" + skip + "}\n",
            "  gate: {needs: part}\n  part: {" + skip + "}\n",
            # Without always(), GitHub skips a job when one that it needs fails.
            "  gate: {if: success(), needs: part}\n  part: {runs-on: x}\n",
            "  gate: {needs: part}\n  part: {runs-on: x}\n",
            # The renamed check of 2026-12-28.
            "  g: {name: \"${{ github.event.changes.body && 'unused' || 'gate' }}\"}\n",
        ):
            for event in ("pull_request", "pull_request_target"):
                with self.subTest(jobs=jobs, event=event):
                    self.assertTrue(problems(jobs, f"{event}: {{types: [opened, edited]}}"))
        self.assertEqual(problems("  gate: {" + skip + "}\n", "pull_request: {types: [opened]}"), [])
        self.assertEqual(problems("  gate: {if: github.event_name == 'merge_group'}\n"), [])


class VellumProductSmokeWiringTests(unittest.TestCase):
    """Static workflow wiring only. Never import or run the smoke driver here."""

    NATIVE_RUNNERS = {
        "windows-x64": {"runner": "windows-latest", "vs-arch": "x64"},
        "windows-arm64": {"runner": "windows-11-arm", "vs-arch": "ARM64"},
        "linux-x64": {"runner": "ubuntu-24.04"},
        "linux-arm64": {"runner": "ubuntu-24.04-arm"},
    }

    def test_lint_suite_never_imports_the_smoke_driver(self) -> None:
        source = Path(__file__).read_text(encoding="utf-8")
        imported = [
            node for node in ast.walk(ast.parse(source))
            if (isinstance(node, ast.Import)
                and any(alias.name.split(".")[0] == "vellum_product_smoke" for alias in node.names))
            or (isinstance(node, ast.ImportFrom)
                and (node.module or "").split(".")[0] == "vellum_product_smoke")
        ]
        self.assertEqual(imported, [])
        self.assertNotIn('REPO_ROOT / "tools/ci"', "\n".join(
            line for line in source.splitlines() if "sys.path" in line))

    def test_driver_behaviour_tests_run_as_a_separate_lint_step(self) -> None:
        text = _workflow_text()
        self.assertIn("python3 tools/scripts/test_vellum_product_smoke.py", text)
        self.assertIn("tools/scripts/test_vellum_product_smoke.py", _scope_paths())
        self.assertLess(text.index("python3 tools/scripts/test_workflow_lint.py"),
                        text.index("python3 tools/scripts/test_vellum_product_smoke.py"))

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
        self.assertEqual(set(workflow["jobs"]), {"select-platform", "smoke", "ledger"})
        self.assertEqual(set(workflow["on"]), {"workflow_dispatch"})
        inputs = workflow["on"]["workflow_dispatch"]["inputs"]
        self.assertEqual(set(inputs), {"platform", "vellum_run_id", "vellum_artifact"})
        choice = inputs["platform"]
        self.assertEqual(choice["type"], "choice")
        self.assertEqual(choice["required"], "true")
        self.assertNotIn("default", choice)
        self.assertEqual(choice["options"], ["darwin-arm64", "windows-x64", "windows-arm64",
                                             "linux-x64", "linux-arm64"])
        for name in ("vellum_run_id", "vellum_artifact"):
            self.assertEqual(inputs[name]["type"], "string")
            self.assertEqual(inputs[name]["default"], "")

        selector = workflow["jobs"]["select-platform"]
        self.assertEqual(selector["runs-on"], "ubuntu-24.04")
        self.assertNotIn("continue-on-error", selector)
        self.assertNotIn("if", selector)
        # The pinned smoke and the artifact ledger are exclusive on the selector's mode.
        self.assertEqual(smoke["if"], "needs.select-platform.outputs.mode == 'pinned'")
        ledger = workflow["jobs"]["ledger"]
        self.assertEqual(ledger["if"], "needs.select-platform.outputs.mode == 'artifact'")
        self.assertEqual(ledger["needs"], "select-platform")
        self.assertEqual(ledger["runs-on"], "${{ matrix.runner }}")
        self.assertNotIn("continue-on-error", smoke)
        self.assertNotIn("continue-on-error", ledger)
        self.assertEqual(selector["outputs"], {
            "matrix": "${{ steps.matrix.outputs.matrix }}",
            "mode": "${{ steps.matrix.outputs.mode }}",
            "vellum_run_id": "${{ steps.matrix.outputs.vellum_run_id }}",
            "vellum_artifact": "${{ steps.matrix.outputs.vellum_artifact }}",
        })
        checkout = {
            "uses": "actions/checkout@v7.0.1",
            "with": {"persist-credentials": "false"},
        }
        self.assertEqual(selector["steps"], [checkout, {
            "name": "Resolve the selected smoke platform",
            "id": "matrix",
            "shell": "bash",
            "env": {
                "PLATFORM": "${{ inputs.platform }}",
                "VELLUM_RUN_ID": "${{ inputs.vellum_run_id }}",
                "VELLUM_ARTIFACT": "${{ inputs.vellum_artifact }}",
            },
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

    def test_ledger_job_checks_the_artifact_before_it_configures(self) -> None:
        steps = self.read_smoke_workflow()["jobs"]["ledger"]["steps"]
        names = [step.get("name") for step in steps]
        order = ["Verify the Vellum producer run and its artifact", "Download the Vellum SDK artifact",
                 "Check the artifact is the requested platform and commit",
                 "Configure Pulp in Vellum mode", "Build", "Run the ledger's tests"]
        self.assertEqual([names.index(name) for name in order],
                         sorted(names.index(name) for name in order))
        by_name = {step["name"]: step for step in steps if "name" in step}
        download = by_name["Download the Vellum SDK artifact"]["with"]
        self.assertEqual(download["repository"], "Generous-Corp/vellum")
        self.assertEqual(download["run-id"], "${{ needs.select-platform.outputs.vellum_run_id }}")
        # The download names the one artifact the producer check verified, by ID.
        self.assertEqual(download["artifact-ids"], "${{ steps.run.outputs.artifact_id }}")
        self.assertNotIn("name", download)
        producer = by_name["Verify the Vellum producer run and its artifact"]
        self.assertEqual(producer["id"], "run")
        self.assertIn("vellum_product_smoke.py producer-run", producer["run"])
        self.assertNotIn("${{", producer["run"])
        # The jobs use the selector's checked values, never the raw dispatch inputs.
        ledger_env = self.read_smoke_workflow()["jobs"]["ledger"]["env"]
        self.assertEqual(ledger_env["VELLUM_RUN_ID"], "${{ needs.select-platform.outputs.vellum_run_id }}")
        self.assertEqual(ledger_env["VELLUM_ARTIFACT"],
                         "${{ needs.select-platform.outputs.vellum_artifact }}")
        report = by_name["Report the ledger's tests and skips"]
        self.assertIn("vellum_product_smoke.py ledger-report", report["run"])
        check = by_name["Check the artifact is the requested platform and commit"]
        self.assertIn("vellum_product_smoke.py artifact-sdk vellum-sdk", check["run"])
        self.assertNotIn("${{", check["run"])
        configure = by_name["Configure Pulp in Vellum mode"]
        self.assertEqual(configure["env"]["VELLUM_DIR"], "${{ steps.vellum.outputs.vellum_dir }}")
        for flag in ('-DVellum_DIR="$VELLUM_DIR"', "-DPULP_UI_FROM_VELLUM_IN_TREE=ON",
                     "-DPULP_BUILD_TESTS=ON"):
            self.assertIn(flag, configure["run"])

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



class WorkflowLintWorkflowTests(unittest.TestCase):
    def test_vellum_platform_closure_uploads_portable_manifests(self) -> None:
        workflow = REPO_ROOT / ".github/workflows/vellum-platform-closure.yml"
        export = _find_step(workflow.read_text(encoding="utf-8"), "Export one closure manifest per unit")
        self.assertIn("tools/scripts/vellum_closure.py manifest --portable", export)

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

    def test_scope_and_verdict_use_trusted_default_branch_helpers(self) -> None:
        """A candidate policy edit cannot make the required check skip itself."""
        workflow = yaml.safe_load(self.text)
        jobs = workflow["jobs"]
        for job_name in ("scope", "workflow-lint"):
            with self.subTest(job=job_name):
                checkout = next(
                    step for step in jobs[job_name]["steps"]
                    if str(step.get("uses", "")).startswith("actions/checkout@")
                )
                self.assertEqual(
                    checkout["with"]["ref"],
                    "${{ github.event.repository.default_branch }}",
                )
                self.assertEqual(checkout["with"]["path"], "trusted-workflow")
                run = "\n".join(
                    str(step.get("run", "")) for step in jobs[job_name]["steps"]
                )
                self.assertIn(
                    "trusted-workflow/tools/ci/workflow_lint_scope.py", run
                )
                self.assertNotIn(
                    "python3 tools/ci/workflow_lint_scope.py", run,
                    "scope/verdict must not execute candidate policy code",
                )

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

    ACTIONLINT_USES = "raven-actions/actionlint@b2c081142d48083ced1b35912160cab58b91b816"

    @staticmethod
    def _actionlint_steps(text: str) -> list[dict]:
        """The parsed steps named actionlint; comments and strings elsewhere never count."""
        workflow = yaml.safe_load(text)
        return [
            step
            for job in workflow["jobs"].values()
            for step in job.get("steps", [])
            if step.get("name") == "actionlint"
        ]

    def _assert_pinned_actionlint(self, text: str) -> None:
        steps = self._actionlint_steps(text)
        self.assertEqual(len(steps), 1, "expected exactly one actionlint step")
        self.assertEqual(steps[0].get("uses"), self.ACTIONLINT_USES)
        self.assertEqual(
            steps[0].get("with"),
            {"matcher": True, "shellcheck": False, "pyflakes": False, "flags": ""},
        )

    def test_actionlint_step_keeps_core_actionlint_enabled(self) -> None:
        self._assert_pinned_actionlint(self.text)

    def test_actionlint_pin_in_a_comment_does_not_satisfy_the_assertion(self) -> None:
        # The expected pin appears only in a comment; the active `uses:` differs.
        text = (
            "jobs:\n  lint:\n    steps:\n      - name: actionlint\n"
            f"        # uses: {self.ACTIONLINT_USES} # v2.3.0\n"
            "        uses: raven-actions/actionlint@0000000000000000000000000000000000000000\n"
            "        with:\n          matcher: true\n          shellcheck: false\n"
            "          pyflakes: false\n          flags: ''\n"
        )
        with self.assertRaises(AssertionError):
            self._assert_pinned_actionlint(text)
        self._assert_pinned_actionlint(text.replace("0" * 40, "b2c081142d48083ced1b35912160cab58b91b816"))


class VellumPlatformClosureWorkflowTests(unittest.TestCase):
    def setUp(self) -> None:
        path = REPO_ROOT / ".github/workflows/vellum-platform-closure.yml"
        self.job = yaml.safe_load(path.read_text(encoding="utf-8"))["jobs"]["export"]
        self.steps = self.job["steps"]

    def test_windows_arm64_export_uses_the_standard_hosted_runner(self) -> None:
        self.assertEqual(
            self.job["runs-on"],
            '${{ inputs.platform == \'windows-arm64\' && fromJSON(\'["windows-11-arm"]\') || fromJSON(inputs.runs_on_json) }}',
        )
        describe = next(step for step in self.steps if step.get("name") == "Describe the export")
        self.assertEqual(
            describe["env"]["IMAGE_NAME_INPUT"],
            "${{ inputs.platform == 'windows-arm64' && 'windows-11-arm' || inputs.runner_image_name }}",
        )

    def test_windows_arm64_configure_selects_native_arm64_and_the_locked_renderer(self) -> None:
        step = next(step for step in self.steps if step.get("name") == "Configure")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cmake = root / "cmake"
            cmake.write_text('#!/bin/bash\nprintf "%s\\n" "$@"\n', encoding="utf-8")
            cmake.chmod(0o755)
            for platform in ("windows-arm64", "windows-x64"):
                with self.subTest(platform=platform):
                    result = subprocess.run(
                        ["bash", "-c", step["run"]], cwd=root, capture_output=True,
                        text=True, encoding="utf-8", timeout=30, check=True,
                        env={**os.environ, "PATH": f"{root}{os.pathsep}{os.environ['PATH']}",
                             "PLATFORM": platform, "CONFIGURE_ARGS": "", "CANDIDATE_M161": "false",
                             "SKIA_DIR": "C:/runner/Skia generation"},
                    )
                    args = result.stdout.splitlines()
                    if platform == "windows-arm64":
                        self.assertEqual(args[args.index("-A") + 1], "ARM64")
                        self.assertIn("-DPULP_SKIA_AUTOFETCH=OFF", args)
                    else:
                        self.assertNotIn("-A", args)
                    self.assertIn("-DSKIA_DIR:PATH=C:/runner/Skia generation", args)

    def test_windows_arm64_export_checks_the_configured_target(self) -> None:
        export = next(step for step in self.steps if step.get("name") == "Export one closure manifest per unit")
        self.assertIn('if platform == "windows-arm64":', export["run"])
        self.assertIn('violations.extend(windows_arm64_platform_violations(manifest))', export["run"])

    def test_windows_arm64_bootstrap_does_not_install_linux_packages(self) -> None:
        step = next(step for step in self.steps if step.get("name") == "Install the platform toolchain")
        self.assertEqual(step["if"], "inputs.toolchain_command != '' || inputs.platform == 'windows-arm64'")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, result in (("setup.sh", 'printf "%s\\n" "$PULP_UI" "$@"'), ("python3", "exit 99")):
                script = root / name
                script.write_text(f"#!/bin/bash\n{result}\n", encoding="utf-8")
                script.chmod(0o755)
            for command in ("", "auto"):
                with self.subTest(command=command):
                    result = subprocess.run(
                        ["bash", "-c", step["run"]], cwd=root, capture_output=True,
                        text=True, encoding="utf-8", timeout=30, check=True,
                        env={**os.environ, "PATH": f"{root}{os.pathsep}{os.environ['PATH']}",
                             "PLATFORM": "windows-arm64", "TOOLCHAIN_COMMAND": command, "PULP_UI": "vellum"},
                    )
                    self.assertEqual(result.stdout.splitlines(), ["none", "--ci", "--deps-only"])

    def test_windows_fetch_exports_a_cmake_path_without_carriage_return(self) -> None:
        step = next(step for step in self.steps if step.get("name") == "Fetch the locked Skia and Dawn")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            scripts = {
                "cygpath": 'printf "%s\\n" "$2"',
                "python3": r"""case "$*" in *--print-cache-dest*) printf '%s\r\n' 'C:\cache root\skia';; esac""",
            }
            for name, body in scripts.items():
                script = root / name
                script.write_text(f"#!/bin/bash\n{body}\n", encoding="utf-8")
                script.chmod(0o755)
            github_env = root / "env"
            subprocess.run(
                ["bash", "-c", step["run"]], cwd=root, timeout=30, check=True,
                env={**os.environ, "PATH": f"{root}{os.pathsep}{os.environ['PATH']}",
                     "RUNNER_OS": "Windows", "RUNNER_TEMP": tmp, "GITHUB_ENV": str(github_env),
                     "SKIA_PLATFORM": "windows-arm64", "CANDIDATE_M161": "false"},
            )
            self.assertEqual(github_env.read_bytes(), b"SKIA_DIR=C:/cache root/skia\n")

    def test_closure_checkout_keeps_committed_line_endings(self) -> None:
        # A Windows runner checks out with core.autocrlf=true, which makes the
        # record's patch_set pulp_blob a CRLF blob Pulp never committed. The
        # setting has to change before the checkout, on every platform.
        checkout = next(index for index, step in enumerate(self.steps)
                        if str(step.get("uses", "")).startswith("actions/checkout@"))
        line_endings = [index for index, step in enumerate(self.steps)
                        if "git config --global core.autocrlf false" in step.get("run", "")]
        self.assertTrue(line_endings, "no step sets core.autocrlf=false")
        step = self.steps[line_endings[0]]
        self.assertLess(line_endings[0], checkout)
        self.assertNotIn("if", step)
        self.assertEqual(step.get("shell"), "bash")
        self.assertIn("git config --global core.eol lf", step["run"])

    def test_reusable_skia_platform_input_is_optional_like_dispatch(self) -> None:
        workflow = yaml.safe_load((REPO_ROOT / ".github/workflows/vellum-platform-closure.yml").read_text(encoding="utf-8"))
        triggers = workflow.get("on", workflow.get(True))
        for trigger in ("workflow_dispatch", "workflow_call"):
            with self.subTest(trigger=trigger):
                self.assertFalse(triggers[trigger]["inputs"]["skia_platform"].get("required", False))

    def test_closure_codemodel_query_exists_before_configure(self) -> None:
        step = next(step for step in self.steps if step.get("name") == "Configure")
        commands = step["run"].splitlines()
        query_directory = "build-closure/.cmake/api/v1/query"
        create_directory = f"mkdir -p {query_directory}"
        create_query = f"touch {query_directory}/codemodel-v2"
        configure = next(line for line in commands if line.startswith("cmake -S . -B build-closure "))
        self.assertIn(create_directory, commands)
        self.assertIn(create_query, commands)
        self.assertLess(commands.index(create_directory), commands.index(create_query))
        self.assertLess(commands.index(create_query), commands.index(configure))

    def test_closure_configures_only_release_even_with_multi_config(self) -> None:
        step = next(step for step in self.steps if step.get("name") == "Configure")
        configure = step["run"].split("cmake -S . -B build-closure", 1)[1]
        release_args = configure.split('"${args[@]}"', 1)[1]
        self.assertIn("-DCMAKE_BUILD_TYPE=Release", release_args)
        self.assertIn("-DCMAKE_CONFIGURATION_TYPES=Release", release_args)

    def test_closure_configures_with_the_published_skia_generation(self) -> None:
        fetch = next(step for step in self.steps if step.get("name") == "Fetch the locked Skia and Dawn")
        configure = next(step for step in self.steps if step.get("name") == "Configure")
        self.assertLess(self.steps.index(fetch), self.steps.index(configure))
        self.assertNotIn("--dest", fetch["run"])
        self.assertEqual(fetch["run"].count('--cache-root "$cache_root"'), 2)
        self.assertIn("--print-cache-dest", fetch["run"])
        self.assertIn('"SKIA_DIR=$skia_dir" >> "$GITHUB_ENV"', fetch["run"])
        self.assertIn('-DSKIA_DIR:PATH="$SKIA_DIR"', configure["run"].split('"${args[@]}"', 1)[1])

    def test_closure_passes_the_ios_platform_architecture_to_cmake(self) -> None:
        step = next(step for step in self.steps if step.get("name") == "Configure")
        self.assertEqual(step["env"]["PLATFORM"], "${{ steps.inputs.outputs.platform }}")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cmake = root / "cmake"
            cmake.write_text('#!/bin/bash\nprintf "%s\\n" "$@"\n', encoding="utf-8")
            cmake.chmod(0o755)
            for platform, candidate, architectures in [
                ("darwin-arm64", False, ["-DCMAKE_OSX_ARCHITECTURES:STRING=arm64"]),
                ("ios-device-arm64", False, ["-DCMAKE_OSX_ARCHITECTURES:STRING=arm64"]),
                ("ios-simulator-arm64", False, ["-DCMAKE_OSX_ARCHITECTURES:STRING=arm64"]),
                ("linux-x64", False, []),
                ("wasm32", False, []),
                ("darwin-arm64", True, ["-DCMAKE_OSX_ARCHITECTURES:STRING=arm64"]),
                ("linux-x64", True, []),
                ("windows-x64", True, []),
            ]:
                with self.subTest(platform=platform, candidate=candidate):
                    result = subprocess.run(
                        ["bash", "-c", step["run"]], cwd=root, capture_output=True,
                        text=True, encoding="utf-8", timeout=30,
                        env={**os.environ, "PATH": f"{root}{os.pathsep}{os.environ['PATH']}",
                             "PLATFORM": platform, "CONFIGURE_ARGS": "-G\nNinja",
                             "CANDIDATE_M161": str(candidate).lower(),
                             "SKIA_DIR": str(root / "Skia generation")},
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    args = result.stdout.splitlines()
                    self.assertEqual([arg for arg in args if arg.startswith("-DCMAKE_OSX_ARCHITECTURES")],
                                     architectures)
                    self.assertEqual(args[args.index("-G") + 1], "Ninja")
                    self.assertEqual("-DPULP_SKIA_AUTOFETCH=OFF" in args,
                                     candidate or platform == "darwin-arm64")
                    self.assertEqual("-DPULP_USE_GPU_RUNTIME=ON" in args, platform == "darwin-arm64")

    def test_darwin_gpu_runtime_input_is_declared_and_validated_before_configure(self) -> None:
        workflow = yaml.safe_load((REPO_ROOT / ".github/workflows/vellum-platform-closure.yml").read_text(encoding="utf-8"))
        triggers = workflow.get("on", workflow.get(True))
        for trigger in ("workflow_dispatch", "workflow_call"):
            self.assertIn("gpu_runtime_commit", triggers[trigger]["inputs"])
        names = [step.get("name") for step in self.steps]
        self.assertLess(names.index("Validate the Darwin gpu-runtime pin"), names.index("Configure"))

    def test_gpu_runtime_commit_rejects_bad_commit_platform_and_renderer_lock(self) -> None:
        import prepare_vellum_gpu_runtime as helper
        with tempfile.TemporaryDirectory() as td:
            source = Path(td)
            (source / "tools/deps").mkdir(parents=True)
            (source / "pulp.lock").write_text(json.dumps({"vellum": {"tag": "v0.2.8", "sha": "9b6edb5fb2fef91e6a999d674b03a6bbf9404835"}}), encoding="utf-8")
            (source / "tools/deps/manifest.json").write_text(json.dumps({"dependencies": [{"name": "vellum-gpu-runtime", "version": "0.2.8 (9b6edb5f)", "source_kind": "fetchcontent", "repository": "https://github.com/Generous-Corp/vellum.git", "upstream": {"ref": "9b6edb5fb2fef91e6a999d674b03a6bbf9404835", "commit": "9b6edb5fb2fef91e6a999d674b03a6bbf9404835"}}]}), encoding="utf-8")
            with self.assertRaisesRegex(SystemExit, "full 40-hex"):
                helper.prepare(source, "darwin-arm64", "branch-name", "a" * 64)
            with self.assertRaisesRegex(SystemExit, "only for darwin-arm64"):
                helper.prepare(source, "linux-x64", "a" * 40, "a" * 64)
            commit = "a" * 40
            remote = {
                (commit, "gpu-runtime/renderer-lock.json"): json.dumps({"platforms": {"macos-arm64": {"sha256": "b" * 64}}}),
                (commit, "CMakeLists.txt"): "    VERSION 0.2.9\n",
            }
            with mock.patch.object(helper, "read_remote", side_effect=lambda c, path: remote[(c, path)]):
                with self.assertRaisesRegex(SystemExit, "lock digest.*b{64}.*f{64}"):
                    helper.prepare(source, "darwin-arm64", commit, "f" * 64)

    def test_gpu_runtime_commit_rewrites_only_the_vellum_pins_of_the_checked_in_files(self) -> None:
        import prepare_vellum_gpu_runtime as helper
        commit, digest = "c" * 40, "d" * 64
        remote = {"gpu-runtime/renderer-lock.json": json.dumps({"platforms": {"macos-arm64": {"sha256": digest}}}),
                  "CMakeLists.txt": "project(vellum\n    VERSION 9.8.7\n    LANGUAGES CXX)\n"}
        paths = ("pulp.lock", "tools/deps/manifest.json")
        with tempfile.TemporaryDirectory() as td:
            source = Path(td)
            (source / "tools/deps").mkdir(parents=True)
            for path in paths:
                shutil.copyfile(REPO_ROOT / path, source / path)
            before = {path: (source / path).read_text(encoding="utf-8") for path in paths}
            pinned = json.loads(before["pulp.lock"])["vellum"]["sha"]
            with mock.patch.object(helper, "read_remote", side_effect=lambda _commit, path: remote[path]):
                self.assertEqual((pinned, "9.8.7"), helper.prepare(source, "darwin-arm64", "", digest))
                self.assertEqual(before, {path: (source / path).read_text(encoding="utf-8") for path in paths})
                self.assertEqual((commit, "9.8.7"), helper.prepare(source, "darwin-arm64", commit, digest))
            after = {path: (source / path).read_text(encoding="utf-8") for path in paths}
        lock = json.loads(before["pulp.lock"])
        lock["vellum"].update(tag="v9.8.7", sha=commit)
        self.assertEqual(lock, json.loads(after["pulp.lock"]))
        # Comparing the whole manifest also proves the neighbouring rows, two of
        # which pin the same Vellum repository, are left alone.
        manifest = json.loads(before["tools/deps/manifest.json"])
        row, = (row for row in manifest["dependencies"] if row["name"] == "vellum-gpu-runtime")
        row["version"] = f"9.8.7 ({commit[:8]})"
        row["upstream"].update(ref=commit, commit=commit)
        self.assertEqual(manifest, json.loads(after["tools/deps/manifest.json"]))
        for path, changed in zip(paths, (2, 3)):
            pairs = list(zip(before[path].splitlines(), after[path].splitlines(), strict=True))
            self.assertEqual(changed, sum(old != new for old, new in pairs), path)

    def test_darwin_configure_rejects_explicit_gpu_runtime_off(self) -> None:
        from vellum_closure import darwin_arm64_platform_violations
        with tempfile.TemporaryDirectory() as td:
            build = Path(td)
            (build / "CMakeCache.txt").write_text("CMAKE_OSX_ARCHITECTURES:STRING=arm64\n", encoding="utf-8")
            options = {"CMAKE_BUILD_TYPE": "Release", "CMAKE_SYSTEM_NAME": "Darwin", "CMAKE_SYSTEM_PROCESSOR": "arm64",
                       "PULP_ENABLE_GPU": "ON", "PULP_HAS_SKIA": "TRUE", "PULP_USE_GPU_RUNTIME": "OFF"}
            from vellum_closure import configure_options_sha256
            data = {"configure": {"options": options, "options_sha256": configure_options_sha256(options),
                                  "identity": {"gpu": True, "skia": True, "system": "Darwin", "processor": "arm64",
                                               "build_type": "Release", "text_shaping": False}}}
            self.assertTrue(darwin_arm64_platform_violations(data, build))

    def test_closure_passes_the_android_ndk_target_to_cmake(self) -> None:
        step = next(step for step in self.steps if step.get("name") == "Configure")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cmake = root / "cmake"
            cmake.write_text('#!/bin/bash\nprintf "%s\\n" "$@"\n', encoding="utf-8")
            cmake.chmod(0o755)
            ndk = root / "ndk" / "30.0.14904198"
            toolchain = ndk / "build/cmake/android.toolchain.cmake"
            toolchain.parent.mkdir(parents=True)
            toolchain.touch()
            env_file = root / "github-env"
            result = subprocess.run(
                ["bash", "-c", step["run"]], cwd=root, capture_output=True,
                text=True, encoding="utf-8", timeout=30,
                env={**os.environ, "PATH": f"{root}{os.pathsep}{os.environ['PATH']}",
                     "PLATFORM": "android-arm64-v8a", "CONFIGURE_ARGS": "-G\nNinja",
                     "SKIA_DIR": str(root / "Skia generation"), "GITHUB_ENV": str(env_file),
                     "ANDROID_NDK_ROOT": str(ndk), "ANDROID_NDK_LATEST_HOME": "",
                     "NDK_REVISION": "30.0.14904198"},
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            args = result.stdout.splitlines()
            self.assertIn(f"-DCMAKE_TOOLCHAIN_FILE:FILEPATH={toolchain}", args)
            self.assertIn("-DANDROID_ABI:STRING=arm64-v8a", args)
            self.assertIn("-DANDROID_PLATFORM:STRING=android-26", args)
            self.assertIn("-DPULP_ANDROID_UI=ON", args)
            self.assertEqual(env_file.read_text(encoding="utf-8").splitlines(),
                             ["ANDROID_NDK_REVISION=30.0.14904198", "ANDROID_API_LEVEL=26"])

    def test_closure_installs_android_ndk_before_configure_and_reuses_the_pin(self) -> None:
        install_index = next(index for index, step in enumerate(self.steps)
                             if step.get("name") == "Install the pinned Android NDK")
        configure_index = next(index for index, step in enumerate(self.steps)
                               if step.get("name") == "Configure")
        install = self.steps[install_index]
        configure = self.steps[configure_index]
        self.assertLess(install_index, configure_index)
        self.assertEqual(install["env"]["NDK_REVISION"], "${{ steps.inputs.outputs.ndk_revision }}")
        self.assertIn('sdkmanager_bin" --install "ndk;$NDK_REVISION"', install["run"])
        self.assertIn('{ yes || true; } | "$sdkmanager_bin" --licenses', install["run"])
        # An unguarded `yes |` exits 141 on SIGPIPE and fails the step under pipefail.
        self.assertNotRegex(install["run"], r'(?m)^\s*yes \|')
        self.assertIn('from vellum_closure import ANDROID_NDK_REVISION',
                      next(step for step in self.steps if step.get("id") == "inputs")["run"])
        self.assertEqual(configure["env"]["NDK_REVISION"], "${{ steps.inputs.outputs.ndk_revision }}")
        self.assertNotIn('expected_ndk="30.0.14904198"', configure["run"])

    def test_candidate_inputs_accept_only_the_recorded_platform_asset(self) -> None:
        from fetch_skia_for_release import CANDIDATE_RECORD

        check = next(step for step in self.steps if step.get("id") == "inputs")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            record = root / CANDIDATE_RECORD
            record.parent.mkdir(parents=True)
            (root / "tools/scripts").symlink_to(REPO_ROOT / "tools/scripts", target_is_directory=True)
            prefix = "https://github.com/danielraffel/skia-builder/releases/download/chrome/m161-attested.3/"
            assets = {key: {"url": prefix + f"skia-build-{archive}-gpu-release.zip", "sha256": sha}
                      for key, archive, sha in (("mac-arm64", "mac-universal", "e9ea44a53827884fea838ff6603e6a7203b4c9002855f5729f99d3b9fbbc92dc"),
                                                ("linux-x64", "linux-x64", "160e69ee2e39e7ad1cdd538564cc5625c08fdb28f160fa4bf27a209846bc35fd"),
                                                ("win-x64", "win-x64", "57436033c670e1fe42155046e16cc2c1e40bb59ffbb9b8ddad1770ac96753883"),
                                                ("ios-simulator-arm64-x86_64", "ios-simulator-arm64-x86_64", "9eaeac48f387c4751bb2920735b010eb6b3471d9854b11728bd401ac457b60c6"))}
            record.write_text(json.dumps({"schema": 1, "skia": {
                "release_tag": "chrome/m161-attested.3", "skia_commit": "140960a2cd66c39054175e602f777a818bc24432", "built_dawn": "34b40be8613254ef6e726db2c1f856707f9fbfb5",
                "release_assets": assets,
            }}), encoding="utf-8")
            output = root / "outputs"

            def check_inputs(platform, asset=""):
                return subprocess.run(["bash", "-c", check["run"]], cwd=root, capture_output=True, text=True,
                                      encoding="utf-8", env={**os.environ, "CANDIDATE_M161": "true", "PLATFORM": platform,
                                           "SKIA_PLATFORM": "", "RENDERER_ASSET": asset,
                                           "UNITS": "foundation", "GITHUB_OUTPUT": str(output)}, timeout=30)

            for platform, key in (("darwin-arm64", "mac-arm64"), ("linux-x64", "linux-x64"), ("windows-x64", "win-x64")):
                with self.subTest(platform=platform):
                    result = check_inputs(platform)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    sha = assets[key]["sha256"]
                    artifact_key = "macos-arm64" if platform == "darwin-arm64" else platform
                    artifact_lines = [line for line in output.read_text(encoding="utf-8").splitlines()
                                      if line.startswith("artifact=")]
                    self.assertEqual(artifact_lines[-1], f"artifact=vellum-closure-{artifact_key}")
                    self.assertIn(f"renderer_sha256={sha}", output.read_text(encoding="utf-8"))
            for platform in ("ios-simulator-arm64", "ios-simulator-arm64-x86_64"):
                with self.subTest(platform=platform):
                    result = check_inputs(platform)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    resolved = dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines())
                    self.assertEqual(resolved["platform"], "ios-simulator-arm64")
                    self.assertEqual(resolved["skia_platform"], "ios-simulator-arm64-x86_64")
                    self.assertEqual(resolved["artifact"], "vellum-closure-ios-simulator-arm64")
            self.assertNotEqual(check_inputs("linux-arm64").returncode, 0)
            self.assertNotEqual(check_inputs("linux-x64", "other-release.zip").returncode, 0)
            record.unlink()
            self.assertNotEqual(check_inputs("linux-x64").returncode, 0)

    def test_export_uses_the_platform_pin_for_fetch_and_metadata(self) -> None:
        from fetch_skia_for_release import manifest_asset

        check = next(step for step in self.steps if step.get("id") == "inputs")
        fetch = next(step for step in self.steps if step.get("name") == "Fetch the locked Skia and Dawn")
        export = next(step for step in self.steps if step.get("name") == "Export one closure manifest per unit")
        describe = next(step for step in self.steps if step.get("name") == "Describe the export")
        self.assertEqual(fetch["env"]["SKIA_PLATFORM"], "${{ steps.inputs.outputs.skia_platform }}")
        self.assertEqual(export["env"]["SKIA_ASSET_SHA256"], "${{ steps.inputs.outputs.renderer_sha256 }}")
        self.assertEqual(describe["env"]["RENDERER_ASSET"], "${{ steps.inputs.outputs.renderer_asset }}")
        triggers = yaml.safe_load((REPO_ROOT / ".github/workflows/vellum-platform-closure.yml")
                                  .read_text(encoding="utf-8"))[True]
        for trigger in ("workflow_dispatch", "workflow_call"):
            legacy = triggers[trigger]["inputs"]["renderer_asset"]
            self.assertFalse(legacy.get("required", False))
            self.assertFalse(legacy.get("default"))

        platforms = {
            "darwin-arm64": ("darwin-arm64", "mac-arm64"),
            "linux-x64": ("linux-x64", "linux-x64"),
            "linux-arm64": ("linux-arm64", "linux-arm64"),
            "windows-x64": ("windows-x64", "win-x64"),
            "windows-arm64": ("windows-arm64", "win-arm64"),
            "ios-device-arm64": ("ios-device-arm64", "ios-device-arm64"),
            "ios-simulator-arm64": ("ios-simulator-arm64-x86_64", "ios-simulator-arm64-x86_64"),
            "android-arm64-v8a": ("android-arm64-v8a", "android-arm64-v8a"),
            "android-x86_64": ("android-x86_64", "android-x86_64"),
            "wasm32": ("wasm", "wasm-wasm32"),
        }

        def check_inputs(platform: str, selector: str, legacy: str, output: Path) -> subprocess.CompletedProcess:
            return subprocess.run(
                ["bash", "-c", check["run"]], cwd=REPO_ROOT, capture_output=True,
                text=True, encoding="utf-8", timeout=30,
                env={**os.environ, "PLATFORM": platform, "SKIA_PLATFORM": selector,
                     "RENDERER_ASSET": legacy, "UNITS": "foundation",
                     "GITHUB_OUTPUT": str(output)},
            )

        for platform, (selector, key) in platforms.items():
            pin_key, asset = manifest_asset(
                selector, REPO_ROOT, closure_m161=platform == "darwin-arm64")
            self.assertEqual(pin_key, key)
            filename = asset["url"].rsplit("/", 1)[-1]
            for selector_input, legacy in [("", ""), (selector, ""), (selector, filename)]:
                with self.subTest(platform=platform, selector=selector_input, renderer_asset=legacy), \
                        tempfile.TemporaryDirectory() as tmp:
                    output = Path(tmp) / "outputs"
                    result = check_inputs(platform, selector_input, legacy, output)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    resolved = dict(line.split("=", 1) for line in output.read_text(encoding="utf-8").splitlines())
                    self.assertEqual(resolved, {
                        "platform": platform,
                        "artifact": f"vellum-closure-{platform}",
                        "skia_platform": selector,
                        "renderer_asset": filename,
                        "renderer_sha256": asset["sha256"],
                        "ndk_revision": "30.0.14904198",
                    })
                    closure = Path(tmp) / "closure"
                    closure.mkdir()
                    result = subprocess.run(
                        ["bash", "-c", describe["run"]], cwd=REPO_ROOT, capture_output=True,
                        text=True, encoding="utf-8", timeout=30,
                        env={**os.environ, "PLATFORM": platform, "RENDERER_ASSET": resolved["renderer_asset"],
                             "IMAGE_NAME_INPUT": "fixture", "ImageVersion": "20261208.1",
                             "GPU_RUNTIME_COMMIT": "9b6edb5fb2fef91e6a999d674b03a6bbf9404835" if platform == "darwin-arm64" else "",
                             "GITHUB_SHA": "a" * 40, "RUNNER_TEMP": tmp,
                             "ANDROID_NDK_REVISION": "30.0.14904198" if platform.startswith("android-") else "",
                             "ANDROID_API_LEVEL": "26" if platform.startswith("android-") else ""},
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    metadata = json.loads((closure / "export.json").read_text(encoding="utf-8"))
                    self.assertEqual(metadata["renderer_asset_name"], filename)

        for selector, legacy, error in [
            ("ios-simulator-arm64-x86_64", "skia-build-linux-x64-gpu-release.zip", "renderer_asset"),
            ("ios-device-arm64", "", "skia_platform"),
        ]:
            with self.subTest(selector=selector, renderer_asset=legacy), tempfile.TemporaryDirectory() as tmp:
                output = Path(tmp) / "outputs"
                result = check_inputs("ios-simulator-arm64", selector, legacy, output)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(error, result.stderr)
                self.assertFalse(output.exists())

    def test_official_export_requires_release_targets_and_skia_links(self) -> None:
        from fetch_skia_for_release import keyed_cache_dest, manifest_asset
        from vellum_closure import fetchcontent_pins

        export = next(step for step in self.steps if step.get("name") == "Export one closure manifest per unit")
        upload = next(step for step in self.steps if step.get("name") == "Upload the manifests")
        self.assertLess(self.steps.index(export), self.steps.index(upload))
        self.assertNotIn("if", export)
        self.assertNotIn("if", upload)
        self.assertFalse(export.get("continue-on-error", False))

        # The gpu-device unit carries the device layer and the WGSL tooling.
        required = ["pulp-gpu-device", "pulp-wgsl"]
        optional = "pulp-skia-chromium-raw-ptr-compat"
        canvas = ["pulp-canvas", "pulp-bundled-fonts"]
        simulator_selector = "ios-simulator-arm64-x86_64"
        _, asset = manifest_asset(simulator_selector, REPO_ROOT)
        _, other_asset = manifest_asset("ios-device-arm64", REPO_ROOT)
        asset_sha = asset["sha256"]
        cases = [
            ("gpu-device", ["Release"], [*required, optional], False, None, ""),
            ("gpu-device", ["Release"], required, False, None, ""),
            ("gpu-device", ["Release"], [], False, None, f"missing required targets: {', '.join(required)}"),
            ("gpu-device", ["Debug", "Release"], required, False, None, "expected Release codemodel, got 'Debug'"),
            ("canvas", ["Release"], canvas, True, asset_sha, ""),
            ("canvas", ["Release"], canvas, True, None, "pulp-canvas compiles against Skia but records no Skia link input"),
            ("canvas", ["Release"], canvas, False, None, "iOS closure requires PULP_ENABLE_GPU and PULP_HAS_SKIA"),
            ("canvas", ["Release"], canvas, True, other_asset["sha256"], "Skia link input does not match the platform asset"),
        ]
        sdk_cases = [
            ("ios-device-arm64", "STRING=iphoneos", "iphoneos", ""),
            ("ios-device-arm64", "PATH=/Applications/Xcode.app/Contents/Developer/Platforms/"
             "iPhoneOS.platform/Developer/SDKs/iPhoneOS27.2.sdk", "iphoneos27.2", ""),
            ("ios-simulator-arm64", "PATH=/Applications/Xcode.app/Contents/Developer/Platforms/"
             "iPhoneSimulator.platform/Developer/SDKs/iPhoneSimulator27.2.sdk", "iphonesimulator27.2", ""),
            # A versioned identifier the Apple toolchain cannot resolve is not an SDK the build used.
            ("ios-simulator-arm64", "STRING=iphonesimulator99.0", "iphonesimulator99.0", "does not resolve to an installed"),
            ("ios-device-arm64", "", None, "CMAKE_OSX_SYSROOT"),
            ("ios-simulator-arm64", "", None, "CMAKE_OSX_SYSROOT"),
            ("ios-device-arm64", "STRING=iphonesimulator", None, "CMAKE_OSX_SYSROOT"),
            ("ios-simulator-arm64", "STRING=iphoneos", None, "CMAKE_OSX_SYSROOT"),
            ("ios-simulator-arm64", "PATH=/private/tmp/Unknown.sdk", None, "CMAKE_OSX_SYSROOT"),
        ]
        export_cases = [
            (*case, "ios-simulator-arm64", "STRING=iphonesimulator", "iphonesimulator", "arm64", "") for case in cases
        ] + [
            ("gpu-device", ["Release"], required, False, None, error, platform, sdk, expected, "arm64", "")
            for platform, sdk, expected, error in sdk_cases
        ] + [
            ("gpu-device", ["Release"], required, False, None, error, "ios-simulator-arm64",
             "STRING=iphonesimulator", "iphonesimulator", arch, processor)
            for arch, processor, error in [
                ("arm64", "arm64", ""),
                ("arm64", "x86_64", "CMAKE_SYSTEM_PROCESSOR"),
                ("x86_64", "", "CMAKE_OSX_ARCHITECTURES"),
                ("arm64;x86_64", "arm64", "CMAKE_OSX_ARCHITECTURES"),
                ("", "arm64", "CMAKE_OSX_ARCHITECTURES"),
                (None, "arm64", "CMAKE_OSX_ARCHITECTURES"),
            ]
        ]
        export_cases = [(*case, {}) for case in export_cases]
        # Correct headers and asset digest, but the generation names no Skia archive.
        export_cases.append(
            ("canvas", ["Release"], canvas, True, asset_sha,
             "pulp-canvas compiles against Skia but records no Skia link input", "ios-simulator-arm64",
             "STRING=iphonesimulator", "iphonesimulator", "arm64", "", {"no_archive": True}))
        foundation = ["pulp-events", "pulp-platform", "pulp-runtime", "pulp-simd"]
        for options, error in [
            ({}, ""),
            ({"gpu": "OFF"}, "iOS closure requires PULP_ENABLE_GPU"),
            ({"skia": "0"}, "iOS closure requires PULP_ENABLE_GPU and PULP_HAS_SKIA"),
            ({"release": "Debug"}, "configure identity build_type disagrees with the codemodel"),
            ({"flags": "-arch x86_64 -arch arm64 -isysroot /SDKs/iPhoneSimulator27.2.sdk"}, "iOS compile recipe requires -arch arm64 and a matching -isysroot"),
            ({"flags": "-arch arm64 --target=x86_64-apple-ios16.0-simulator -isysroot /SDKs/iPhoneSimulator27.2.sdk"}, "iOS compile recipe requires -arch arm64 and a matching -isysroot"),
            ({"flags": "-arch arm64 -isysroot /SDKs/iPhoneOS27.2.sdk"}, "iOS compile recipe requires -arch arm64 and a matching -isysroot"),
            ({"flags": ""}, "iOS compile recipe requires -arch arm64 and a matching -isysroot"),
            ({"xcode_arch": "arm64"}, ""),
            ({"xcode_arch": "x86_64"}, "Xcode ARCHS='x86_64'"),
            ({"xcode_arch": "arm64", "EXCLUDED_ARCHS[sdk=iphonesimulator*]": "arm64"}, "Xcode EXCLUDED_ARCHS"),
            ({"xcode_arch": "arm64", "OTHER_CPLUSPLUSFLAGS": "-target x86_64-apple-ios16.0-simulator"},
             "Xcode OTHER_CPLUSPLUSFLAGS"),
        ]:
            export_cases.append(
                ("foundation", ["Release"], foundation, True, None, error, "ios-simulator-arm64",
                 "STRING=iphonesimulator", "iphonesimulator", "arm64", "", options)
            )
        for (unit, configurations, names, skia_enabled, link_sha, error,
             platform, sdk, expected, arch, processor, settings) in export_cases:
            with self.subTest(unit=unit, configurations=configurations, targets=names, skia=skia_enabled,
                              link_sha=link_sha, platform=platform, sdk=sdk, arch=arch, settings=settings,
                              processor=processor), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                (root / "tools").symlink_to(REPO_ROOT / "tools", target_is_directory=True)
                # Patch only the trusted driver subprocess in the fixture interpreter.
                wrapper = root / "python3"
                support = REPO_ROOT / "tools/scripts/vellum_closure_test_support.py"
                wrapper.write_text(f'#!/bin/sh\nexec {shlex.quote(sys.executable)} '
                                   f'{shlex.quote(str(support))} "$@"\n', encoding="utf-8")
                wrapper.chmod(0o755)
                build = root / "build-closure"
                reply = build / ".cmake/api/v1/reply"
                reply.mkdir(parents=True)
                xcode_arch = settings.get("xcode_arch")
                no_archive = settings.get("no_archive", False)
                generator = "Xcode" if xcode_arch else "Ninja"
                # The Apple toolchain resolves an SDK identifier to the SDK directory; this host has none.
                device_sdk = make_sdk(root / "iPhoneOS27.2.sdk")
                simulator_sdk = make_sdk(root / "iPhoneSimulator27.2.sdk")
                xcrun = root / "xcrun"
                xcrun.write_text(
                    '#!/bin/bash\ncase "$2" in\n'
                    f'  iphonesimulator|iphonesimulator27.2) echo {shlex.quote(str(simulator_sdk))};;\n'
                    f'  iphoneos|iphoneos27.2) echo {shlex.quote(str(device_sdk))};;\n'
                    '  *) exit 1;;\nesac\n', encoding="utf-8")
                xcrun.chmod(0o755)
                if sdk.startswith("PATH=/Applications/"):
                    # An installed Xcode SDK path, standing in for the fixture's own SDK directory.
                    sdk = "PATH=" + str(device_sdk if "iPhoneOS" in sdk else simulator_sdk)
                cache = f"CMAKE_BUILD_TYPE:STRING={settings.get('release', 'Release')}\n"
                cache += f"CMAKE_GENERATOR:INTERNAL={generator}\n"
                if arch is not None:
                    cache += f"CMAKE_OSX_ARCHITECTURES:STRING={arch}\n"
                if sdk:
                    cache += f"CMAKE_OSX_SYSROOT:{sdk}\n"
                cache += "CMAKE_CXX_COMPILER:FILEPATH=/usr/bin/clang++\n"
                gpu = settings.get("gpu", "ON")
                skia = settings.get("skia", str(int(skia_enabled or unit != "canvas")))
                cache += f"PULP_ENABLE_GPU:BOOL={gpu}\nPULP_HAS_SKIA:INTERNAL={skia}\n"
                if xcode_arch:
                    cache += f"CMAKE_XCODE_ATTRIBUTE_ARCHS:UNINITIALIZED={xcode_arch}\n"
                    # The plutil transport is stubbed so Linux can exercise the generated project checks.
                    plutil = root / "plutil"
                    plutil.write_text('#!/bin/bash\ncat "${@: -1}"\n', encoding="utf-8")
                    plutil.chmod(0o755)
                    project = build / "Fixture.xcodeproj/project.pbxproj"
                    project.parent.mkdir()
                    objects = {
                        "project": {"buildConfigurationList": "configs", "targets": names},
                        "configs": {"buildConfigurations": ["release"]},
                        "release": {"name": "Release", "buildSettings": {
                            "ARCHS": xcode_arch, "SDKROOT": "iphonesimulator",
                            **{key: value for key, value in settings.items() if key != "xcode_arch"},
                        }},
                    }
                    objects.update({name: {"name": name, "buildConfigurationList": "configs"} for name in names})
                    project.write_text(json.dumps({"rootObject": "project", "objects": objects}), encoding="utf-8")
                system = build / "CMakeFiles/4.4.3/CMakeSystem.cmake"
                system.parent.mkdir(parents=True)
                system.write_text(
                    'set(CMAKE_HOST_SYSTEM_NAME "Darwin")\nset(CMAKE_HOST_SYSTEM_PROCESSOR "arm64")\n'
                    f'set(CMAKE_SYSTEM_NAME "iOS")\nset(CMAKE_SYSTEM_PROCESSOR "{processor}")\n'
                    'set(CMAKE_CROSSCOMPILING "TRUE")\nset(CMAKE_SYSTEM_LOADED 1)\n', encoding="utf-8")
                (build / "CMakeCache.txt").write_text(cache, encoding="utf-8")
                (build / "vellum-unit-headers.txt").touch()
                (reply / "index-fixture.json").write_text(json.dumps({"reply": {
                    "codemodel-v2": {"kind": "codemodel", "jsonFile": "codemodel.json"},
                }}), encoding="utf-8")
                refs = []
                for name in names:
                    filename = f"{name}.json"
                    target = {"id": name, "name": name, "type": "STATIC_LIBRARY"}
                    if name == "pulp-canvas" and skia_enabled:
                        skia = (keyed_cache_dest(str(root / "skia-cache"), simulator_selector, link_sha)
                                if link_sha else root / "external/skia-build")
                        include = skia / "build/include"
                        include.mkdir(parents=True)
                        if link_sha:
                            (skia / ".skia-asset-sha256").write_text(link_sha, encoding="utf-8")
                            archive = skia / "build/ios-gpu/lib/Release/simulator-arm64/libskia.a"
                            if not no_archive:
                                archive.parent.mkdir(parents=True)
                                archive.write_bytes(b"skia archive")
                            files = [] if no_archive else [{
                                "path": archive.relative_to(skia).as_posix(),
                                "sha256": hashlib.sha256(b"skia archive").hexdigest(), "size": 12}]
                            (skia / ".skia-generation-manifest.json").write_text(
                                json.dumps({"asset_sha256": link_sha, "files": files}), encoding="utf-8")
                        target["compileGroups"] = [{
                            "includes": [{"path": include.as_posix()}],
                            "defines": [{"define": "PULP_HAS_SKIA=1"}],
                        }]
                    if not xcode_arch:
                        group = target.setdefault("compileGroups", [{}])[0]
                        sdk_path = ("/SDKs/iPhoneOS27.2.sdk" if platform == "ios-device-arm64"
                                    else "/SDKs/iPhoneSimulator27.2.sdk")
                        local_sdk = make_sdk(root / Path(sdk_path).name)
                        flags = settings.get("flags", f"-arch arm64 -isysroot {sdk_path} {PULP_APPLE_FLAGS}")
                        group["compileCommandFragments"] = [{
                            "fragment": flags.replace(sdk_path, str(local_sdk))
                        }]
                    (reply / filename).write_text(json.dumps(target), encoding="utf-8")
                    refs.append({"jsonFile": filename})
                (reply / "codemodel.json").write_text(json.dumps({"configurations": [
                    {"name": configuration, "targets": refs} for configuration in configurations
                ]}), encoding="utf-8")
                result = subprocess.run(["bash", "-c", export["run"]], cwd=root,
                                        capture_output=True, text=True, encoding="utf-8",
                                        env={**os.environ, "PATH": f"{root}{os.pathsep}{os.environ['PATH']}",
                                             "RUNNER_TEMP": tmp, "UNITS": unit, "PLATFORM": platform,
                                             "SKIA_ASSET_SHA256": asset_sha}, timeout=30)
                if error:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(error, result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    manifest = json.loads((root / f"closure/{unit}.json").read_text(encoding="utf-8"))
                    self.assertEqual([target["name"] for target in manifest["targets"]], names)
                    options = manifest["configure"]["options"]
                    identity = manifest["configure"]["identity"]
                    # Vellum checks the target identity before it compares the SDK family.
                    self.assertEqual((identity["system"], identity["processor"]), ("iOS", "arm64"))
                    self.assertEqual(options["CMAKE_SYSTEM_PROCESSOR"], "arm64")
                    self.assertEqual(options["CMAKE_OSX_SYSROOT"], expected)
                    self.assertEqual(options["CMAKE_OSX_ARCHITECTURES"], "arm64")
                    if link_sha:
                        pin = fetchcontent_pins(REPO_ROOT)["skia"]
                        self.assertEqual(manifest["targets"][0]["external_link_inputs"], [{
                            "dependency": "skia", "source": pin["source"], "pin": pin["pin"],
                            "asset_sha256": asset_sha,
                            "archive": {"path": f"@external/skia/{pin['pin']}/build/ios-gpu/lib/Release/simulator-arm64/libskia.a",
                                        "sha256": hashlib.sha256(b"skia archive").hexdigest()},
                        }])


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
        # Read-only: no apply input, no mutation authority, and no write-scoped token.
        self.assertNotIn("inputs", document["on"]["workflow_dispatch"] or {})
        self.assertNotIn("--apply", text)
        self.assertNotIn("mutation_machine", text)
        self.assertNotIn("shipyard runner tag", text)
        self.assertNotIn(": write", text)
        self.assertNotIn("github.event_name == 'schedule'", text)
        self.assertIn("runner steward --repo", text)
        self.assertNotIn("--arm-unqueued", text)
        self.assertIn("--json", text)
        self.assertNotIn("dispatch_recovery", text)
        self.assertNotIn("shipyard-merge-steward.yml",
                         (REPO_ROOT / ".github" / "schedule-backstop.json").read_text(encoding="utf-8"))
        self.assertIn("actions: read", text)
        self.assertIn("actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1", text)
        self.assertIn("actions/upload-artifact@cf430e030ddbb5b0abf93d22962f4752f3646cd9", text)
        self.assertEqual(text.count("run_steward_with_retry()"), 1)

    def test_steward_policy_refusals_use_exact_codes_and_fail_closed(self) -> None:
        text = STEWARD_WORKFLOW.read_text(encoding="utf-8")
        self.assertIn('{"waiting_head_approval", "waiting_required"}', text)
        self.assertIn('error.get("code") not in allowed', text)
        self.assertNotIn('all(test("waiting_head_approval|waiting_required"))', text)
        self.assertIn('report = json.load(open(sys.argv[1], encoding="utf-8"))', text)
        self.assertIn("report must contain a repos array", text)
        self.assertIn('>"$attempt_report"', text)
        self.assertIn('cat "$attempt_report"', text)


class X11DiagnosisTests(unittest.TestCase):
    def test_ctest_run_with_failure_child_counts_as_failed(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            report = Path(directory) / "attempt.xml"
            report.write_text(
                '<testsuite><testcase name="mapping and unmapping updates the on-screen state" '
                'status="run"><failure /></testcase></testsuite>',
                encoding="utf-8",
            )
            self.assertEqual(
                x11_diagnosis.read_attempt(
                    report, ["mapping and unmapping updates the on-screen state"]
                ),
                {"mapping and unmapping updates the on-screen state": "fail"},
            )


CROSS_PLATFORM_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "cross-platform-check.yml"


class X11DispatchGuardTests(unittest.TestCase):
    """Pin the X11 diagnosis isolation in cross-platform-check.yml (r1-f1..f3)."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = CROSS_PLATFORM_WORKFLOW.read_text(encoding="utf-8")
        cls.document = yaml.load(cls.text, Loader=yaml.BaseLoader)
        cls.jobs = cls.document["jobs"]

    def test_x11_dispatch_only_runs_the_advisory_matrix(self) -> None:
        for name in ("linux", "linux-arm64", "windows-runner", "windows", "android", "tracking-issues"):
            condition = self.jobs[name]["if"]
            self.assertIn("!inputs.x11_ref_a", condition, name)
            self.assertIn("!inputs.x11_ref_b", condition, name)
        # Ordinary dispatches and schedules still reach the x11 job's absence:
        # it needs a dispatch AND a ref, so neither can start it.
        condition = self.jobs["x11-diagnosis"]["if"]
        self.assertIn("github.event_name == 'workflow_dispatch'", condition)
        self.assertIn("inputs.x11_ref_a != ''", condition)
        self.assertIn("inputs.x11_ref_b != ''", condition)
        # Primary-repository schedules keep running the nightly jobs.
        self.assertIn(
            "(github.event_name != 'schedule' || github.repository == vars.PULP_PRIMARY_REPO)",
            self.jobs["linux"]["if"],
        )
        # X11 dispatches get their own concurrency group per run id.
        self.assertIn("inputs.x11_ref_a || inputs.x11_ref_b", self.document["concurrency"]["group"])
        self.assertIn("github.run_id", self.document["concurrency"]["group"])

    def test_tracking_baseline_excludes_x11_diagnostic_runs(self) -> None:
        self.assertIn("X11 diagnosis (diagnostic, not a nightly)", self.document["run-name"])
        steps = self.jobs["tracking-issues"]["steps"]
        script = next(step["run"] for step in steps if step.get("id") == "range")
        match = re.search(r'--jq "(.+)" \\', script)
        self.assertIsNotNone(match)
        jq_filter = match.group(1).replace('\\"', '"').replace("${run_id}", "9")
        runs = {
            "workflow_runs": [
                {"id": 8, "display_title": "X11 diagnosis (diagnostic, not a nightly)", "head_sha": "x11sha"},
                {"id": 7, "display_title": "Cross-platform check", "head_sha": "nightlysha"},
            ]
        }
        import shutil

        jq = shutil.which("jq")
        if jq is None:
            self.skipTest("jq not installed")
        result = subprocess.run(
            [jq, "-r", jq_filter], input=json.dumps(runs), text=True, encoding="utf-8", capture_output=True, check=True
        )
        self.assertEqual(result.stdout.strip(), "nightlysha")

    def test_x11_dispatch_guard_is_primary_repository_only(self) -> None:
        condition = self.jobs["x11-diagnosis"]["if"]
        self.assertIn("github.repository == vars.PULP_PRIMARY_REPO", condition)
        # A fork (repository != primary) must evaluate the whole guard false.
        for event, repository, refs, expected in (
            ("workflow_dispatch", "fork/pulp", True, False),
            ("workflow_dispatch", "primary/pulp", True, True),
            ("workflow_dispatch", "primary/pulp", False, False),
            ("schedule", "primary/pulp", True, False),
        ):
            expr = condition
            expr = expr.replace("github.event_name", repr(event))
            expr = expr.replace("github.repository", repr(repository))
            expr = expr.replace("vars.PULP_PRIMARY_REPO", repr("primary/pulp"))
            expr = re.sub(r"inputs\.x11_ref_[ab] != ''", "True" if refs else "False", expr)
            expr = expr.replace("&&", " and ").replace("||", " or ")
            self.assertEqual(eval(expr), expected, (event, repository, refs))  # noqa: S307

    def _run_guard(self, **overrides: str) -> subprocess.CompletedProcess:
        env = {
            **os.environ, "DEFAULT_BRANCH": "main", "DISPATCH_REF_PROTECTED": "false",
            "GITHUB_REF_TYPE": "branch", "GITHUB_REF_NAME": "throwaway/x11", **overrides,
        }
        script = self.jobs["x11-diagnosis"]["steps"][0]["run"]
        return subprocess.run(
            ["bash", "-e", "-c", script], env=env, text=True, encoding="utf-8", capture_output=True, check=False
        )

    def test_x11_code_never_runs_in_a_cache_scope_other_runs_restore(self) -> None:
        # The job runs the code its refs name, which can write the cache of the
        # ref the run started on, so the guard precedes every checkout and
        # nothing lets the job continue past it.
        steps = self.jobs["x11-diagnosis"]["steps"]
        self.assertEqual(steps[0]["name"], "Refuse a dispatch whose caches other runs restore")
        for key in ("if", "continue-on-error"):
            self.assertNotIn(key, steps[0])
        for step in steps:
            if "run" in step:
                self.assertNotIn("if", step, "a condition could run it after a refusal")
        self.assertEqual(
            steps[0]["env"],
            {
                "DEFAULT_BRANCH": "${{ github.event.repository.default_branch }}",
                "DISPATCH_REF_PROTECTED": "${{ github.ref_protected }}",
            },
        )
        allowed = self._run_guard()
        self.assertEqual(allowed.returncode, 0, allowed.stdout + allowed.stderr)
        for case in (
            {"GITHUB_REF_NAME": "main"},
            {"GITHUB_REF_NAME": "trunk", "DEFAULT_BRANCH": "trunk"},
            {"GITHUB_REF_NAME": "release/1.2"},
            {"GITHUB_REF_NAME": "v1.2.3", "GITHUB_REF_TYPE": "tag"},
            {"DISPATCH_REF_PROTECTED": "true"},
            {"DISPATCH_REF_PROTECTED": ""},
            {"DEFAULT_BRANCH": ""},
        ):
            with self.subTest(case=case):
                refused = self._run_guard(**case)
                self.assertEqual(refused.returncode, 1, refused.stdout + refused.stderr)
                self.assertIn("::error title=X11 diagnosis::", refused.stdout)

    def test_x11_job_has_no_cache_step(self) -> None:
        uses = [step["uses"] for step in self.jobs["x11-diagnosis"]["steps"] if "uses" in step]
        self.assertTrue(uses, "control: the scan found the job's actions")
        for action in uses:
            self.assertRegex(action, r"^actions/(checkout|upload-artifact)@")


if __name__ == "__main__":
    unittest.main(verbosity=2)
