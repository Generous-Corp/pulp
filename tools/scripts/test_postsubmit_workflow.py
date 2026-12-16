#!/usr/bin/env python3
"""Tests for the postsubmit tier: .github/workflows/postsubmit.yml and
tools/ci/postsubmit.py.

The tier calls other workflows on a tip of main. A called workflow inherits the
caller's event, ref and github context, so the properties that keep it honest
are structural: every lane in tools/ci/postsubmit_tier.json is a real call of a
callable workflow, the caller grants what the called workflow declares, a
called workflow's concurrency group cannot collide with its own standalone
run, the run fits under the stale-run reaper for every event that starts it,
and the verdict reads every lane from evidence that a skipped workflow cannot
fake. The script tests cover the rule that a skipped or cancelled lane is not
green and the provenance of the last tested run.

Conditions are checked by parsing them, not by looking for text in them. A
guard is enforced only when it is a top-level conjunct of the job's `if:`; the
same text inside an `||` can be overridden. The budget drops a job only when a
small evaluator proves its `if:` false for the event and the caller's inputs;
anything the evaluator cannot decide counts as runnable.
"""
from __future__ import annotations

import copy
import json
import pathlib
import re
import sys
import tempfile
import unittest

import yaml

ROOT = pathlib.Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github" / "workflows"
sys.path.insert(0, str(ROOT / "tools" / "ci"))

import base_poison_detector  # noqa: E402
import postsubmit  # noqa: E402

# GitHub's default job timeout, for a job that declares none.
DEFAULT_JOB_TIMEOUT = 360
# Minutes a postsubmit run may wait for a hosted runner before its longest
# lane starts. The reaper ages a run from its start, queue time included.
QUEUE_ALLOWANCE = 5
POSTSUBMIT_GROUP = "postsubmit-${{ github.ref }}"
STATUS_FUNCTIONS = {"always", "success", "failure", "cancelled"}
ISSUE_WRITE = re.compile(r"\bgh\s+issue\s+(create|comment|close|edit|reopen|delete|lock|transfer)\b"
                         r"|/issues\b|actions/github-script")


def load(name: str) -> dict:
    return yaml.safe_load((WORKFLOWS / name).read_text(encoding="utf-8"))


def triggers(workflow: dict) -> dict:
    # PyYAML reads the bare key `on` as the boolean True.
    on = workflow.get(True, workflow.get("on"))
    if isinstance(on, str):
        return {on: None}
    if isinstance(on, list):
        return {name: None for name in on}
    return on or {}


def reaper_cutoff() -> int:
    reaper = (WORKFLOWS / "stale-run-reaper.yml").read_text(encoding="utf-8")
    return int(re.search(r"github\.event\.inputs\.in_progress_max_minutes \|\| '(\d+)'", reaper).group(1))


def needs_of(job: dict) -> list[str]:
    needs = job.get("needs") or []
    return [needs] if isinstance(needs, str) else list(needs)


# --- A small parser for GitHub Actions expressions ---------------------------
#
# It covers the forms these workflows use: || && ! == != < <= > >=, parens,
# 'strings', numbers, true/false/null, dotted context references and function
# calls. Anything else is a parse error, which the structural checks treat as
# a failure.

_TOKEN = re.compile(r"""\s*(?:
    (?P<op>\|\||&&|==|!=|<=|>=|<|>|!|\(|\)|,)
  | '(?P<str>(?:[^']|'')*)'
  | (?P<num>-?\d+(?:\.\d+)?)
  | (?P<ident>[A-Za-z_][A-Za-z0-9_-]*(?:\.(?:[A-Za-z_][A-Za-z0-9_-]*|\*))*)
)""", re.VERBOSE)


class ExpressionError(ValueError):
    pass


def _tokens(text: str) -> list[tuple[str, str]]:
    out, pos = [], 0
    text = text.strip()
    while pos < len(text):
        match = _TOKEN.match(text, pos)
        if not match or match.end() == pos:
            raise ExpressionError(f"cannot parse {text[pos:]!r} in {text!r}")
        pos = match.end()
        kind = match.lastgroup
        value = match.group(kind)
        out.append((kind, value.replace("''", "'") if kind == "str" else value))
    return out


def parse_expression(text: str):
    """Parse one expression (with or without its ${{ }}) into a tuple tree:
    ("or", *ops), ("and", *ops), ("not", op), ("cmp", op, left, right),
    ("str", s), ("num", n), ("lit", True|False|None), ("ref", "a.b"),
    ("call", name, *args)."""
    text = text.strip()
    whole = re.fullmatch(r"\$\{\{(.*)\}\}", text, re.DOTALL)
    if whole:
        text = whole.group(1)
    tokens = _tokens(text)
    pos = 0

    def peek():
        return tokens[pos] if pos < len(tokens) else (None, None)

    def take(kind=None, value=None):
        nonlocal pos
        token = peek()
        if token[0] is None or (kind and token[0] != kind) or (value and token[1] != value):
            raise ExpressionError(f"expected {value or kind} at token {pos} of {text!r}")
        pos += 1
        return token

    def disjunction():
        ops = [conjunction()]
        while peek() == ("op", "||"):
            take()
            ops.append(conjunction())
        return ops[0] if len(ops) == 1 else ("or", *ops)

    def conjunction():
        ops = [comparison()]
        while peek() == ("op", "&&"):
            take()
            ops.append(comparison())
        return ops[0] if len(ops) == 1 else ("and", *ops)

    def comparison():
        left = unary()
        if peek()[0] == "op" and peek()[1] in {"==", "!=", "<", "<=", ">", ">="}:
            op = take()[1]
            return ("cmp", op, left, unary())
        return left

    def unary():
        if peek() == ("op", "!"):
            take()
            return ("not", unary())
        return primary()

    def primary():
        kind, value = peek()
        if (kind, value) == ("op", "("):
            take()
            inner = disjunction()
            take("op", ")")
            return inner
        if kind == "str":
            take()
            return ("str", value)
        if kind == "num":
            take()
            return ("num", float(value))
        if kind == "ident":
            take()
            if value in {"true", "false", "null"}:
                return ("lit", {"true": True, "false": False, "null": None}[value])
            if peek() == ("op", "("):
                take()
                args = []
                if peek() != ("op", ")"):
                    args.append(disjunction())
                    while peek() == ("op", ","):
                        take()
                        args.append(disjunction())
                take("op", ")")
                return ("call", value.lower(), *args)
            return ("ref", value)
        raise ExpressionError(f"unexpected token {value!r} in {text!r}")

    tree = disjunction()
    if pos != len(tokens):
        raise ExpressionError(f"trailing tokens in {text!r}")
    return tree


def conjuncts(tree) -> list:
    """The top-level && operands. An || at the top is one operand, so a guard
    inside it is not a conjunct."""
    if tree[0] == "and":
        return [leaf for op in tree[1:] for leaf in conjuncts(op)]
    return [tree]


def template_expressions(template: str) -> list:
    """The parsed ${{ }} segments of a string such as a concurrency group."""
    return [parse_expression(body) for body in re.findall(r"\$\{\{(.*?)\}\}", str(template))]


def is_equality(tree, a, b) -> bool:
    return tree[0] == "cmp" and tree[1] == "==" and {tree[2], tree[3]} == {a, b}


UNKNOWN = object()


def _truthy(value) -> bool:
    return value not in (False, None, "", 0)


def _render(value) -> str:
    if value is None:
        return ""
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, float) and value.is_integer():
        return str(int(value))
    return str(value)


def evaluate(tree, env: dict, has_needs: bool = True):
    """Evaluate with three values: a value, or UNKNOWN when it depends on
    something env does not fix (a job result, an unbound context)."""
    kind = tree[0]
    if kind in {"str", "num", "lit"}:
        return tree[1]
    if kind == "ref":
        return env.get(tree[1], UNKNOWN)
    if kind == "not":
        value = evaluate(tree[1], env, has_needs)
        return UNKNOWN if value is UNKNOWN else not _truthy(value)
    if kind == "and":
        values = [evaluate(op, env, has_needs) for op in tree[1:]]
        if any(v is not UNKNOWN and not _truthy(v) for v in values):
            return False
        return UNKNOWN if UNKNOWN in values else values[-1]
    if kind == "or":
        values = [evaluate(op, env, has_needs) for op in tree[1:]]
        if any(v is not UNKNOWN and _truthy(v) for v in values):
            return True
        return UNKNOWN if UNKNOWN in values else values[-1]
    if kind == "cmp":
        left, right = evaluate(tree[2], env, has_needs), evaluate(tree[3], env, has_needs)
        if left is UNKNOWN or right is UNKNOWN or type(left) is not type(right) or tree[1] not in {"==", "!="}:
            return UNKNOWN
        if isinstance(left, str):
            left, right = left.lower(), right.lower()  # GitHub compares strings case-insensitively
        return (left == right) if tree[1] == "==" else (left != right)
    if kind == "call":
        name, args = tree[1], tree[2:]
        if name == "always":
            return True
        if name == "success":
            return UNKNOWN if has_needs else True
        if name == "failure":
            return UNKNOWN if has_needs else False
        if name == "cancelled":
            return UNKNOWN  # a run can be cancelled whatever the needs
        if name == "format":
            values = [evaluate(arg, env, has_needs) for arg in args]
            if UNKNOWN in values or not isinstance(values[0], str):
                return UNKNOWN
            return re.sub(r"\{(\d+)\}", lambda m: _render(values[1 + int(m.group(1))]), values[0])
        return UNKNOWN
    return UNKNOWN


def _uses_status_function(tree) -> bool:
    if tree[0] == "call" and tree[1] in STATUS_FUNCTIONS:
        return True
    return any(isinstance(op, tuple) and _uses_status_function(op) for op in tree[1:])


def job_condition(job: dict, env: dict):
    """True, False or UNKNOWN for whether the job runs. A condition without a
    status function runs only on success() of its needs, as GitHub adds it."""
    has_needs = bool(needs_of(job))
    if "if" not in job:
        return evaluate(("call", "success"), env, has_needs)
    try:
        tree = parse_expression(str(job["if"]))
    except ExpressionError:
        return UNKNOWN
    if not _uses_status_function(tree):
        tree = ("and", ("call", "success"), tree)
    value = evaluate(tree, env, has_needs)
    return value if value is UNKNOWN else _truthy(value)


# The value select's guard fixes for both sides of
# `github.repository == vars.PULP_PRIMARY_REPO`. Binding them equal is sound
# only because test_select_is_fork_guarded... proves the guard is a top-level
# conjunct of select's `if:`, and every other job needs select to have run.
PRIMARY = "<primary repository>"


def caller_env(event: str, caller_job: dict, called: dict) -> dict:
    """The context a called workflow's jobs see when postsubmit calls them."""
    env = {
        "github.event_name": event,
        "github.ref": "refs/heads/main",
        "github.repository": PRIMARY,
        "vars.PULP_PRIMARY_REPO": PRIMARY,
    }
    declared = (triggers(called).get("workflow_call") or {}).get("inputs") or {}
    given = caller_job.get("with") or {}
    for name, spec in declared.items():
        env[f"inputs.{name}"] = given.get(name, (spec or {}).get("default"))
    return env


def runnable_jobs(called: dict, env: dict) -> dict:
    """Every called job whose condition is not provably false."""
    return {name: job for name, job in called["jobs"].items() if job_condition(job, env) is not False}


def budget_overruns(caller: dict, lane: str, called: dict, cutoff: int) -> list[tuple[str, str, int]]:
    """(event, job, minutes) for every needs chain that, with select, the
    queue allowance and the verdict, reaches the reaper's cutoff, for every
    event that starts the caller."""
    overruns = []
    for event in triggers(caller):
        jobs = runnable_jobs(called, caller_env(event, caller["jobs"][lane], called))

        def chain(name: str) -> int:
            before = max((chain(need) for need in needs_of(jobs[name]) if need in jobs), default=0)
            return before + jobs[name].get("timeout-minutes", DEFAULT_JOB_TIMEOUT)

        for name in jobs:
            total = (caller["jobs"]["select"]["timeout-minutes"] + QUEUE_ALLOWANCE + chain(name)
                     + caller["jobs"]["verdict"]["timeout-minutes"])
            if total >= cutoff:
                overruns.append((event, name, total))
    return overruns


def concurrency_problems(workflow: dict, called: dict[str, dict]) -> list[str]:
    """The caller's group must be exactly POSTSUBMIT_GROUP and must not be
    cancelled in progress. A called workflow's group must have github.workflow
    as one of its expressions (in a called workflow it is the caller's name),
    so it cannot equal the group of the workflow's own standalone run."""
    problems = []
    concurrency = workflow.get("concurrency") or {}
    if not isinstance(concurrency, dict) or concurrency.get("group") != POSTSUBMIT_GROUP:
        problems.append(f"postsubmit: concurrency group is not exactly {POSTSUBMIT_GROUP!r}")
    elif concurrency.get("cancel-in-progress") is not False:
        problems.append("postsubmit: cancel-in-progress is not false")
    for name, lane in called.items():
        lane_concurrency = lane.get("concurrency")
        if lane_concurrency is None:
            continue
        group = lane_concurrency.get("group") if isinstance(lane_concurrency, dict) else lane_concurrency
        try:
            expressions = template_expressions(group)
        except ExpressionError as exc:
            problems.append(f"{name}: {exc}")
            continue
        if ("ref", "github.workflow") not in expressions:
            problems.append(f"{name}: concurrency group has no ${{{{ github.workflow }}}} expression")
        if group == POSTSUBMIT_GROUP:
            problems.append(f"{name}: concurrency group equals the caller's")
    return problems


def guard_problems(workflow: dict) -> list[str]:
    """Where select's fork guard or a job's dependence on select can be bypassed."""
    problems = []
    jobs = workflow["jobs"]
    select = conjuncts(parse_expression(str(jobs["select"].get("if", "true"))))
    if not any(is_equality(c, ("ref", "github.repository"), ("ref", "vars.PULP_PRIMARY_REPO")) for c in select):
        problems.append("select: the fork guard is not a top-level conjunct")
    if not any(is_equality(c, ("ref", "github.ref"), ("str", "refs/heads/main")) for c in select):
        problems.append("select: the main-only guard is not a top-level conjunct")
    for name, job in jobs.items():
        if name == "select":
            continue
        if "select" not in needs_of(job):
            problems.append(f"{name}: does not need select")
        condition = conjuncts(parse_expression(str(job.get("if", "true"))))
        if not any(is_equality(c, ("ref", "needs.select.outputs.run"), ("str", "true")) for c in condition):
            problems.append(f"{name}: needs.select.outputs.run == 'true' is not a top-level conjunct")
    return problems


def lane_result_template(lane: str):
    """The lane's verdict input: its own computed result when the call
    succeeded, 'no-result' when it reported none, else the call's result."""
    return parse_expression(
        f"needs.{lane}.result == 'success' && (needs.{lane}.outputs.result || 'no-result') "
        f"|| needs.{lane}.result")


def verdict_wiring_problems(workflow: dict, lanes) -> list[str]:
    problems = []
    verdict = workflow["jobs"]["verdict"]
    if ("call", "always") not in conjuncts(parse_expression(str(verdict.get("if", "true")))):
        problems.append("verdict: always() is not a top-level conjunct, so a red lane skips it")
    step = next((s for s in verdict.get("steps") or [] if "postsubmit.py verdict" in str(s.get("run", ""))), None)
    if step is None:
        return problems + ["verdict: no step runs postsubmit.py verdict"]
    passed = re.findall(r'--lane "([A-Za-z0-9_-]+)=\$\{([A-Z_][A-Z0-9_]*)\}"', step["run"])
    names = [lane for lane, _ in passed]
    if sorted(names) != sorted(lanes):
        problems.append(f"verdict: passes lanes {sorted(names)}, the tier has {sorted(lanes)}")
    env = step.get("env") or {}
    for lane, var in passed:
        value = str(env.get(var, ""))
        if not re.fullmatch(r"\s*\$\{\{.*\}\}\s*", value, re.DOTALL) or value.count("${{") != 1:
            problems.append(f"verdict: {var} is not one expression")
            continue
        try:
            tree = parse_expression(value)
        except ExpressionError as exc:
            problems.append(f"verdict: {var}: {exc}")
            continue
        if tree != lane_result_template(lane):
            problems.append(f"verdict: {var} is not the {lane} result template")
    return problems


def issue_writer_problems(caller: dict, lane: str, called: dict) -> list[str]:
    """Every called job that writes issues must be provably off for every
    caller event under the caller's inputs."""
    writers = [name for name, job in called["jobs"].items()
               if any(ISSUE_WRITE.search(str(step.get("run", "")) + str(step.get("uses", "")))
                      for step in job.get("steps") or [])]
    if not writers:
        return [f"{lane}: found no issue-writing job, so this check read nothing"]
    problems = []
    for event in triggers(caller):
        env = caller_env(event, caller["jobs"][lane], called)
        for name in writers:
            if job_condition(called["jobs"][name], env) is not False:
                problems.append(f"{lane}/{name}: may write issues on {event}")
    return problems


class ExpressionTests(unittest.TestCase):
    def test_parses_precedence_and_conjuncts(self):
        tree = parse_expression("${{ a == 'x' && (b || c) && !d }}")
        self.assertEqual(conjuncts(tree), [("cmp", "==", ("ref", "a"), ("str", "x")),
                                           ("or", ("ref", "b"), ("ref", "c")), ("not", ("ref", "d"))])
        self.assertEqual(len(conjuncts(parse_expression("a && b || c"))), 1)

    def test_three_valued_evaluation(self):
        env = {"github.event_name": "push", "inputs.report_issue": False}
        self.assertIs(evaluate(parse_expression("format('{0}', inputs.report_issue) != 'false'"), env), False)
        self.assertEqual(evaluate(parse_expression("format('{0}', inputs.x)"), {"inputs.x": None}), "")
        self.assertIs(evaluate(parse_expression("github.event_name == 'schedule' || unknown.x"), env), UNKNOWN)
        self.assertIs(evaluate(parse_expression("github.event_name == 'schedule' && unknown.x"), env), False)
        self.assertIs(job_condition({"needs": "a"}, env), UNKNOWN)
        self.assertIs(job_condition({"if": "github.event_name == 'push'"}, env), True)

    def test_unparseable_is_rejected(self):
        with self.assertRaises(ExpressionError):
            parse_expression("a == ")
        # A condition the evaluator cannot read counts as runnable.
        self.assertIs(job_condition({"if": "a ==="}, {}), UNKNOWN)


class PostsubmitWorkflowTests(unittest.TestCase):
    def setUp(self):
        self.workflow = load("postsubmit.yml")
        self.jobs = self.workflow["jobs"]
        self.tier = postsubmit.load_tier()

    def test_triggers_are_main_pushes_a_backstop_cron_and_dispatch(self):
        on = triggers(self.workflow)
        self.assertEqual(set(on), {"push", "schedule", "workflow_dispatch"})
        self.assertEqual(on["push"], {"branches": ["main"]})
        # The tier never reports on a pull request or merge group, where it
        # could be mistaken for a gate.

    def test_pushes_coalesce_to_the_newest_tip(self):
        # false keeps the executing run and lets GitHub replace an older
        # pending run with the newest; true would cancel a run that is nearly
        # done every time something merges.
        self.assertEqual(concurrency_problems(self.workflow, {}), [])

    def test_select_is_fork_guarded_and_every_other_job_follows_it(self):
        self.assertEqual(guard_problems(self.workflow), [])

    def test_every_lane_is_a_call_of_a_callable_workflow(self):
        for lane, config in self.tier["lanes"].items():
            with self.subTest(lane=lane):
                job = self.jobs.get(lane)
                self.assertIsNotNone(job, f"postsubmit.yml has no job {lane!r}")
                self.assertEqual(job["uses"], f"./.github/workflows/{config['workflow']}")
                called = load(config["workflow"])
                self.assertIn("workflow_call", triggers(called),
                              f"{config['workflow']} is not callable (no on: workflow_call)")

    def test_caller_grants_what_each_called_workflow_declares(self):
        rank = {"none": 0, "read": 1, "write": 2}
        for lane, config in self.tier["lanes"].items():
            called = load(config["workflow"])
            declared: dict[str, str] = {}
            for block in [called.get("permissions") or {}] + [
                    (job.get("permissions") or {}) for job in called["jobs"].values()]:
                if not isinstance(block, dict):
                    continue
                for scope, level in block.items():
                    if rank.get(level, 0) > rank.get(declared.get(scope, "none"), 0):
                        declared[scope] = level
            granted = self.jobs[lane].get("permissions") or {}
            for scope, level in declared.items():
                with self.subTest(lane=lane, scope=scope):
                    self.assertGreaterEqual(rank.get(granted.get(scope, "none"), 0), rank[level])

    def test_called_concurrency_cannot_collide_with_the_standalone_run(self):
        # A called workflow's github context is the caller's. A group built
        # only from github.ref is the same string for the caller's run and the
        # workflow's own scheduled run on main, so one cancels the other.
        # github.workflow must be one of the group's expressions, not text.
        called = {config["workflow"]: load(config["workflow"]) for config in self.tier["lanes"].values()}
        self.assertTrue(any(c.get("concurrency") for c in called.values()))  # control: a group was read
        self.assertEqual(concurrency_problems(self.workflow, called), [])

    def test_called_issue_reporting_is_off(self):
        # The called nightly files and closes its own tracking issue. A
        # postsubmit run is a different measurement and must leave it alone:
        # the caller passes false and every issue-writing job's own predicate
        # is provably false under it, for every event that starts postsubmit.
        nightly_call = triggers(load("nightly-full-build.yml")).get("workflow_call") or {}
        self.assertIn("report_issue", nightly_call.get("inputs") or {})
        self.assertIs(self.jobs["full-suite"]["with"]["report_issue"], False)
        for lane, config in self.tier["lanes"].items():
            with self.subTest(lane=lane):
                self.assertEqual(issue_writer_problems(self.workflow, lane, load(config["workflow"])), [])

    def test_full_suite_is_judged_by_its_own_computed_result(self):
        # A called workflow whose every job was skipped still reports success,
        # so the verdict reads the result the full suite itself computed.
        for lane, config in self.tier["lanes"].items():
            with self.subTest(lane=lane):
                called_call = triggers(load(config["workflow"])).get("workflow_call") or {}
                output = (called_call.get("outputs") or {}).get("result") or {}
                self.assertEqual(template_expressions(output.get("value", "")),
                                 [("ref", "jobs.report.outputs.result")])

    def test_verdict_reads_every_lane_and_runs_after_failures(self):
        self.assertEqual(set(self.jobs["verdict"]["needs"]), {"select", *self.tier["lanes"]})
        self.assertEqual(verdict_wiring_problems(self.workflow, self.tier["lanes"]), [])

    def test_run_fits_under_the_stale_run_reaper(self):
        # Lanes run in parallel and a lane's jobs run along its `needs`
        # chains, so the run lasts as long as the longest chain of any lane,
        # then the verdict. A reaped run is cancelled whole and leaves no
        # verdict. Every event that starts postsubmit is checked.
        cutoff = reaper_cutoff()
        for lane, config in self.tier["lanes"].items():
            with self.subTest(lane=lane):
                self.assertEqual(budget_overruns(self.workflow, lane, load(config["workflow"]), cutoff), [])

    def test_every_gating_lane_runs_something_on_every_event(self):
        # A called workflow whose every job is skipped reports success to the
        # caller, so a gating lane must have a job that provably runs for
        # every event that starts postsubmit.
        for lane, config in self.tier["lanes"].items():
            if not config["gates"]:
                continue
            called = load(config["workflow"])
            for event in triggers(self.workflow):
                with self.subTest(lane=lane, event=event):
                    env = caller_env(event, self.jobs[lane], called)
                    self.assertTrue(any(job_condition(job, env) is True and "steps" in job
                                        for job in called["jobs"].values()))

    def test_no_job_can_be_mistaken_for_a_required_context(self):
        # The base health detector and the merge queue read required contexts
        # by name. A postsubmit job must never carry one.
        required = set(base_poison_detector.required_contexts())
        self.assertIn("macos", required)  # control: the contract was read
        names = {job.get("name", key) for key, job in self.jobs.items()}
        for config in self.tier["lanes"].values():
            names |= {job.get("name", key) for key, job in load(config["workflow"])["jobs"].items()}
        self.assertFalse(names & required, names & required)


class NegativeControlTests(unittest.TestCase):
    """Each bypass the checks exist for, applied to a copy of the real
    workflows, must be caught."""

    def setUp(self):
        self.workflow = load("postsubmit.yml")
        self.nightly = load("nightly-full-build.yml")
        self.tier = postsubmit.load_tier()
        self.cutoff = reaper_cutoff()

    def mutated(self, job: str, key: str, value) -> dict:
        workflow = copy.deepcopy(self.workflow)
        workflow["jobs"][job][key] = value
        return workflow

    def test_a_disjunct_cannot_override_the_fork_guard(self):
        bypass = self.mutated("select", "if", self.workflow["jobs"]["select"]["if"]
                              + " || github.event_name == 'workflow_dispatch'")
        self.assertTrue(guard_problems(bypass))
        paren = self.mutated("select", "if", "(" + self.workflow["jobs"]["select"]["if"] + ") || true")
        self.assertTrue(guard_problems(paren))

    def test_a_disjunct_cannot_override_the_select_dependency(self):
        for job in ("full-suite", "verdict"):
            with self.subTest(job=job):
                bypass = self.mutated(job, "if", self.workflow["jobs"][job]["if"] + " || always()")
                self.assertTrue(guard_problems(bypass))

    def test_concurrency_key_is_compared_exactly(self):
        for group in ("postsubmit-github.ref", "postsubmit-${{ github.ref }}-x", "${{ github.workflow }}"):
            with self.subTest(group=group):
                literal = copy.deepcopy(self.workflow)
                literal["concurrency"]["group"] = group
                self.assertTrue(concurrency_problems(literal, {}))
        cancelling = copy.deepcopy(self.workflow)
        cancelling["concurrency"]["cancel-in-progress"] = True
        self.assertTrue(concurrency_problems(cancelling, {}))
        for group in ("nightly-github.workflow-${{ github.ref }}", "${{ github.ref }}",
                      "nightly-${{ 'github.workflow' }}-${{ github.ref }}"):
            with self.subTest(called_group=group):
                nightly = copy.deepcopy(self.nightly)
                nightly["concurrency"]["group"] = group
                self.assertTrue(concurrency_problems(self.workflow, {"nightly-full-build.yml": nightly}))

    def test_verdict_must_read_the_lane_output(self):
        steps = copy.deepcopy(self.workflow["jobs"]["verdict"]["steps"])
        step = next(s for s in steps if "env" in s and "FULL_SUITE" in s["env"])
        for fake in (
                # keeps the old substring and still returns success without the output
                "${{ needs.full-suite.result == 'success' && 'success' "
                "|| (needs.full-suite.outputs.result || 'no-result') }}",
                "${{ needs.full-suite.result }}",
                "success ${{ needs.full-suite.result == 'success' && (needs.full-suite.outputs.result "
                "|| 'no-result') || needs.full-suite.result }}"):
            with self.subTest(fake=fake):
                step["env"]["FULL_SUITE"] = fake
                self.assertTrue(verdict_wiring_problems(self.mutated("verdict", "steps", steps),
                                                        self.tier["lanes"]))

    def test_verdict_must_run_after_failures(self):
        self.assertTrue(verdict_wiring_problems(
            self.mutated("verdict", "if", "needs.select.outputs.run == 'true'"), self.tier["lanes"]))

    def test_issue_writer_predicate_must_be_provably_off(self):
        for predicate in (
                self.nightly["jobs"]["tracker"]["if"] + " || github.event_name == 'push'",
                "always() && github.ref == 'refs/heads/main'"):
            with self.subTest(predicate=predicate):
                nightly = copy.deepcopy(self.nightly)
                nightly["jobs"]["tracker"]["if"] = predicate
                self.assertTrue(issue_writer_problems(self.workflow, "full-suite", nightly))
        # And a caller that stops passing false turns it back on.
        caller = copy.deepcopy(self.workflow)
        caller["jobs"]["full-suite"]["with"] = {}
        self.assertTrue(issue_writer_problems(caller, "full-suite", self.nightly))

    def long_job(self, condition: str) -> dict:
        nightly = copy.deepcopy(self.nightly)
        nightly["jobs"]["late"] = {"needs": "report", "if": condition, "runs-on": "ubuntu-latest",
                                   "timeout-minutes": 60, "steps": [{"run": "true"}]}
        return nightly

    def test_budget_keeps_a_report_issue_job_that_admits_false(self):
        overruns = budget_overruns(self.workflow, "full-suite",
                                   self.long_job("always() && format('{0}', inputs.report_issue) != 'true'"),
                                   self.cutoff)
        self.assertIn("late", {job for _, job, _ in overruns})

    def test_budget_keeps_schedule_only_and_dispatch_only_jobs(self):
        for event in ("schedule", "workflow_dispatch"):
            with self.subTest(event=event):
                overruns = budget_overruns(self.workflow, "full-suite",
                                           self.long_job(f"always() && github.event_name == '{event}'"),
                                           self.cutoff)
                self.assertEqual({(e, j) for e, j, _ in overruns}, {(event, "late")})

    def test_budget_drops_only_a_provably_false_job(self):
        # The real tracker is provably off when the caller passes false, so
        # even a long one adds nothing; the same job is counted when it is not.
        nightly = copy.deepcopy(self.nightly)
        nightly["jobs"]["tracker"]["timeout-minutes"] = 60
        self.assertEqual(budget_overruns(self.workflow, "full-suite", nightly, self.cutoff), [])
        caller = copy.deepcopy(self.workflow)
        caller["jobs"]["full-suite"]["with"] = {"report_issue": True}
        self.assertTrue(budget_overruns(caller, "full-suite", nightly, self.cutoff))


REPO = "Generous-Corp/pulp"
WORKFLOW_ID = 4242


def run_payload(run_id: int, started: str, **overrides) -> dict:
    run = {"id": run_id, "path": postsubmit.WORKFLOW_PATH, "workflow_id": WORKFLOW_ID, "event": "push",
           "head_branch": "main", "head_sha": f"sha{run_id}", "status": "completed",
           "conclusion": "success", "run_started_at": started,
           "head_repository": {"id": 1, "full_name": REPO}, "repository": {"id": 1, "full_name": REPO}}
    run.update(overrides)
    return run


def artifact_payload(run: dict, **overrides) -> dict:
    artifact = {"name": postsubmit.VERDICT_ARTIFACT, "expired": False,
                "workflow_run": {"id": run["id"], "head_sha": run["head_sha"], "head_branch": "main",
                                 "head_repository_id": (run["head_repository"] or {}).get("id"),
                                 "repository_id": 1}}
    artifact.update(overrides)
    return artifact


class LastRunTests(unittest.TestCase):
    """Only a green run of this workflow file on the canonical main, with its
    own verdict artifact, is evidence; anything else means test."""

    def last(self, runs: list[dict], artifacts: dict[int, list[dict]], current=None, workflow_path=None):
        def fetch(path: str) -> dict:
            if path.endswith("/actions/workflows/postsubmit.yml"):
                return {"id": WORKFLOW_ID, "path": workflow_path or postsubmit.WORKFLOW_PATH}
            if "/actions/workflows/postsubmit.yml/runs" in path:
                return {"workflow_runs": runs}
            match = re.search(r"/actions/runs/(\d+)/artifacts", path)
            if match:
                return {"artifacts": artifacts.get(int(match.group(1)), [])}
            raise AssertionError(path)
        return postsubmit.last_tested(fetch, REPO, current)[0]

    def test_the_newest_green_run_with_a_verdict_is_the_evidence(self):
        older = run_payload(1, "2026-12-14T08:00:00Z")
        newer = run_payload(2, "2026-12-14T09:00:00Z")
        found = self.last([older, newer], {1: [artifact_payload(older)], 2: [artifact_payload(newer)]})
        self.assertEqual(found, {"sha": "sha2", "started_at": "2026-12-14T09:00:00Z", "run_id": 2})

    def test_a_run_that_decided_not_to_test_is_passed_over(self):
        tested = run_payload(1, "2026-12-14T08:00:00Z")
        skipped = run_payload(2, "2026-12-14T09:00:00Z")
        self.assertEqual(self.last([skipped, tested], {1: [artifact_payload(tested)]})["run_id"], 1)

    def test_runs_that_are_not_evidence_are_rejected(self):
        fork = {"id": 9, "full_name": "someone/pulp"}
        for case, run in {
                "fork run": run_payload(5, "2026-12-14T09:00:00Z", head_repository=fork),
                "fork base": run_payload(5, "2026-12-14T09:00:00Z", repository=fork),
                "no head repository": run_payload(5, "2026-12-14T09:00:00Z", head_repository=None),
                "another workflow": run_payload(5, "2026-12-14T09:00:00Z",
                                                path=".github/workflows/other.yml", workflow_id=7),
                "another workflow id": run_payload(5, "2026-12-14T09:00:00Z", workflow_id=7),
                "not main": run_payload(5, "2026-12-14T09:00:00Z", head_branch="feature"),
                "pull request event": run_payload(5, "2026-12-14T09:00:00Z", event="pull_request"),
                "workflow_run event": run_payload(5, "2026-12-14T09:00:00Z", event="workflow_run"),
                "red": run_payload(5, "2026-12-14T09:00:00Z", conclusion="failure"),
                "cancelled": run_payload(5, "2026-12-14T09:00:00Z", conclusion="cancelled"),
                "in progress": run_payload(5, "2026-12-14T09:00:00Z", status="in_progress", conclusion=None),
        }.items():
            with self.subTest(case=case):
                self.assertIsNone(self.last([run], {5: [artifact_payload(run)]}))

    def test_this_run_is_never_its_own_evidence(self):
        run = run_payload(5, "2026-12-14T09:00:00Z")
        self.assertIsNone(self.last([run], {5: [artifact_payload(run)]}, current=5))

    def test_an_artifact_from_another_run_is_rejected(self):
        run = run_payload(5, "2026-12-14T09:00:00Z")
        other = run_payload(6, "2026-12-14T09:30:00Z", path=".github/workflows/other.yml", workflow_id=7)
        for case, artifact in {
                "another workflow's run": artifact_payload(other),
                "another sha": artifact_payload(run, workflow_run={**artifact_payload(run)["workflow_run"],
                                                                   "head_sha": "x"}),
                "a fork's head": artifact_payload(run, workflow_run={**artifact_payload(run)["workflow_run"],
                                                                     "head_repository_id": 9}),
                "expired": artifact_payload(run, expired=True),
        }.items():
            with self.subTest(case=case):
                self.assertIsNone(self.last([run], {5: [artifact]}))

    def test_ambiguous_evidence_means_test(self):
        older = run_payload(1, "2026-12-14T08:00:00Z")
        newer = run_payload(2, "2026-12-14T09:00:00Z")
        # Two verdicts on the newest run: do not fall back to the older one.
        self.assertIsNone(self.last([older, newer], {1: [artifact_payload(older)],
                                                     2: [artifact_payload(newer), artifact_payload(newer)]}))
        self.assertIsNone(self.last([newer], {2: [artifact_payload(newer)]},
                                    workflow_path=".github/workflows/other.yml"))

    def test_the_walk_is_bounded(self):
        runs = [run_payload(i, f"2026-12-14T{i:02d}:00:00Z") for i in range(1, 31)]
        self.assertIsNone(self.last(runs, {1: [artifact_payload(runs[0])]}))

    def test_a_slow_lookup_gives_up_and_means_test(self):
        now = [0.0]
        run = run_payload(1, "2026-12-14T08:00:00Z")

        def slow(path: str) -> dict:
            now[0] += 30  # each call takes 30 s
            if path.endswith("/actions/workflows/postsubmit.yml"):
                return {"id": WORKFLOW_ID, "path": postsubmit.WORKFLOW_PATH}
            if "/runs?" in path:
                return {"workflow_runs": [run]}
            return {"artifacts": [artifact_payload(run)]}
        found, reason = postsubmit.last_tested(slow, REPO, None, deadline=45, clock=lambda: now[0])
        self.assertIsNone(found)
        self.assertIn("deadline", reason)
        now[0] = 0.0
        self.assertEqual(postsubmit.last_tested(slow, REPO, None, deadline=120,
                                                clock=lambda: now[0])[0]["run_id"], 1)

    def test_cli_writes_nothing_when_the_lookup_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = pathlib.Path(tmp) / "last.json"
            original = postsubmit._gh_fetch

            def broken(path):
                raise OSError("no network")
            postsubmit._gh_fetch = broken
            try:
                self.assertEqual(postsubmit.main(["last-run", "--repo", REPO, "--run-id", "1",
                                                  "--out", str(out)]), 0)
            finally:
                postsubmit._gh_fetch = original
            self.assertFalse(out.exists())

    def test_workflow_reads_history_only_through_last_run(self):
        # No repository-wide artifact lookup by name, and a dispatch reads no
        # history.
        run = next(s for s in load("postsubmit.yml")["jobs"]["select"]["steps"] if s.get("id") == "select")["run"]
        self.assertNotIn("actions/artifacts", run)
        self.assertIn("postsubmit.py last-run", run)
        self.assertRegex(run, r'if \[ "\$EVENT" != "workflow_dispatch" \]; then\s+python3 tools/ci/postsubmit.py last-run')


def compare_payload(chain: list[str], extra: dict[str, str] | None = None, status: str = "ahead",
                    total: int | None = None, merged: dict[str, str] | None = None) -> dict:
    """A compare payload: ``chain`` is first-parent order from base's child to
    head; ``extra`` maps a side commit to its parent (a merged PR's commits);
    ``merged`` maps a merge in ``chain`` to the side commit it merged, its
    second parent."""
    merged = merged or {}
    commits = []
    for index, sha in enumerate(chain):
        parents = [chain[index - 1] if index else "base"]
        if sha in merged:
            parents.append(merged[sha])
        commits.append({"sha": sha, "parents": [{"sha": p} for p in parents]})
    for sha, parent in (extra or {}).items():
        commits.append({"sha": sha, "parents": [{"sha": parent}]})
    return {"status": status, "commits": commits,
            "total_commits": len(commits) if total is None else total}


class SelectTests(unittest.TestCase):
    CADENCE = {"min_merges": 3, "max_hours": 6}
    LAST = {"sha": "base", "started_at": "2026-12-14T10:00:00Z"}

    def select(self, sha, now="2026-12-14T12:00:00Z", last=LAST, compare=None, event="push"):
        return postsubmit.select(event, sha, now, last, compare, self.CADENCE)[0]

    def test_first_run_and_dispatch_always_run(self):
        self.assertTrue(self.select("x", last=None))
        self.assertTrue(self.select("base", event="workflow_dispatch"))

    def test_the_last_tested_commit_is_never_retested(self):
        self.assertFalse(self.select("base", now="2026-12-15T12:00:00Z"))

    def test_counts_first_parent_merges_not_pr_commits(self):
        # Two merges, each bringing side commits: 2 merges, under 3.
        compare = compare_payload(["m1", "m2"], {"pr1": "base", "pr2": "pr1", "pr3": "m1"},
                                  merged={"m1": "pr2", "m2": "pr3"})
        self.assertEqual(postsubmit.first_parent_merges(compare, "m2", "base"), 2)
        self.assertFalse(self.select("m2", compare=compare))
        compare = compare_payload(["m1", "m2", "m3"], {"pr1": "base", "pr2": "base", "pr3": "base"},
                                  merged={"m1": "pr1", "m2": "pr2", "m3": "pr3"})
        self.assertTrue(self.select("m3", compare=compare))

    def test_linear_commits_on_the_chain_are_not_merges(self):
        # Direct pushes (one parent) do not count; only the two merge commits do.
        compare = {"status": "ahead", "total_commits": 4, "commits": [
            {"sha": "l1", "parents": [{"sha": "base"}]},
            {"sha": "m1", "parents": [{"sha": "l1"}, {"sha": "side"}]},
            {"sha": "l2", "parents": [{"sha": "m1"}]},
            {"sha": "m2", "parents": [{"sha": "l2"}, {"sha": "side2"}]}]}
        self.assertEqual(postsubmit.first_parent_merges(compare, "m2", "base"), 2)
        linear = {"status": "ahead", "total_commits": 20, "commits": [
            {"sha": f"c{i}", "parents": [{"sha": "base" if i == 0 else f"c{i-1}"}]} for i in range(20)]}
        self.assertEqual(postsubmit.first_parent_merges(linear, "c19", "base"), 0)
        self.assertFalse(self.select("c19", compare=linear))

    def test_hours_since_the_last_run_started_trigger_a_run(self):
        compare = compare_payload(["m1"])
        self.assertFalse(self.select("m1", now="2026-12-14T15:59:00Z", compare=compare))
        self.assertTrue(self.select("m1", now="2026-12-14T16:00:00Z", compare=compare))

    def test_an_uncountable_window_runs(self):
        for compare in (compare_payload(["m1"], status="diverged"),
                        compare_payload(["m1"], total=300),  # truncated
                        {}):
            with self.subTest(compare=compare):
                self.assertTrue(self.select("m1", compare=compare))

    def test_cli_prints_outputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            last = pathlib.Path(tmp) / "last.json"
            cmp_path = pathlib.Path(tmp) / "compare.json"
            last.write_text(json.dumps(self.LAST), encoding="utf-8")
            cmp_path.write_text(json.dumps(compare_payload(["m1"])), encoding="utf-8")
            self.assertEqual(postsubmit.main(["select", "--event", "push", "--sha", "m1",
                                              "--now", "2026-12-14T11:00:00Z", "--last-run", str(last),
                                              "--compare", str(cmp_path)]), 0)

    def test_checked_in_cadence_is_20_merges_or_6_hours(self):
        self.assertEqual(postsubmit.load_tier()["cadence"], {"min_merges": 20, "max_hours": 6})


class VerdictTests(unittest.TestCase):
    TIER = {"schema_version": 1, "cadence": {"min_merges": 20, "max_hours": 6}, "lanes": {
        "full-suite": {"gates": True, "workflow": "x.yml"},
        "sanitizers": {"gates": True, "workflow": "y.yml"},
        "advisory": {"gates": False, "workflow": "z.yml"},
    }}

    def test_all_gating_lanes_success_is_green(self):
        result = postsubmit.verdict("s", "u", {"full-suite": "success", "sanitizers": "success",
                                               "advisory": "failure"}, self.TIER)
        self.assertTrue(result["green"])
        self.assertEqual(result["not_green"], [])

    def test_skipped_cancelled_or_unreported_lane_is_not_green(self):
        for outcome in ("skipped", "cancelled", "failure", "no-result", ""):
            with self.subTest(outcome=outcome):
                result = postsubmit.verdict("s", "u", {"full-suite": "success", "sanitizers": outcome,
                                                       "advisory": "success"}, self.TIER)
                self.assertFalse(result["green"])
                self.assertEqual(result["not_green"], ["sanitizers"])

    def test_lane_set_must_match_the_tier(self):
        with self.assertRaises(ValueError):
            postsubmit.verdict("s", "u", {"full-suite": "success"}, self.TIER)
        with self.assertRaises(ValueError):
            postsubmit.verdict("s", "u", {"full-suite": "success", "sanitizers": "success",
                                          "advisory": "success", "extra": "success"}, self.TIER)

    def test_cli_writes_json_and_exits_by_verdict(self):
        with tempfile.TemporaryDirectory() as tmp:
            tier = pathlib.Path(tmp) / "tier.json"
            tier.write_text(json.dumps(self.TIER), encoding="utf-8")
            out = pathlib.Path(tmp) / "v.json"
            base = ["verdict", "--sha", "s", "--run-url", "u", "--tier", str(tier), "--out", str(out),
                    "--lane", "full-suite=success", "--lane", "advisory=failure"]
            self.assertEqual(postsubmit.main(base + ["--lane", "sanitizers=success"]), 0)
            self.assertTrue(json.loads(out.read_text(encoding="utf-8"))["green"])
            self.assertEqual(postsubmit.main(base + ["--lane", "sanitizers=skipped"]), 1)
            self.assertFalse(json.loads(out.read_text(encoding="utf-8"))["green"])

    def test_checked_in_tier_gates_on_something(self):
        tier = postsubmit.load_tier()
        self.assertTrue(any(lane["gates"] for lane in tier["lanes"].values()))
        for name, lane in tier["lanes"].items():
            if not lane["gates"]:
                self.assertTrue(lane.get("why_not_gating"), f"{name} does not gate and says no reason")

    def test_tier_schema_is_enforced(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = pathlib.Path(tmp) / "tier.json"
            cadence = {"min_merges": 20, "max_hours": 6}
            for doc in ({"schema_version": 2, "cadence": cadence, "lanes": {"a": {"gates": True}}},
                        {"schema_version": 1, "cadence": cadence, "lanes": {}},
                        {"schema_version": 1, "cadence": cadence, "lanes": {"a": {"gates": "yes"}}},
                        {"schema_version": 1, "cadence": cadence, "lanes": {"a": {"gates": False}}},
                        {"schema_version": 1, "lanes": {"a": {"gates": True}}},
                        {"schema_version": 1, "cadence": {"min_merges": 0, "max_hours": 6},
                         "lanes": {"a": {"gates": True}}}):
                bad.write_text(json.dumps(doc), encoding="utf-8")
                with self.subTest(doc=doc), self.assertRaises(ValueError):
                    postsubmit.load_tier(bad)


if __name__ == "__main__":
    unittest.main()
