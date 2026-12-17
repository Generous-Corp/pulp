#!/usr/bin/env python3
"""Tests for the postsubmit tier: .github/workflows/postsubmit.yml and
tools/ci/postsubmit.py.

The tier calls other workflows on a tip of main. A called workflow inherits the
caller's event, ref and github context. This lint checks only contracts it can
check exactly, by equality, never by evaluating or searching a condition:

- the guard, select and verdict conditions, the lane call's inputs and the
  verdict step are each compared whole against the text below;
- every concurrency group is rendered for each run that can hold it (the
  postsubmit run, each lane called from it, each lane run on its own) and the
  rendered groups must differ;
- every job declares its permissions, and only the named reporter job of a
  lane (and the caller's call of that lane) holds issues: write;
- the reaper budget counts every job the workflow can start, whatever its
  condition, each matrix at full size, at its timeout.

What it cannot check exactly is listed in the follow-up issue for this tier,
not approximated here. The script tests cover the select, last-run and
verdict rules.
"""
from __future__ import annotations

import copy
import json
import math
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
PRIMARY = "Generous-Corp/pulp"

# The exact contracts. Change them here and in postsubmit.yml together.
SELECT_IF = "github.repository == vars.PULP_PRIMARY_REPO && github.ref == 'refs/heads/main'"
LANE_IF = "needs.select.outputs.run == 'true'"
# always() so a red or cancelled lane still gets a verdict; the only other
# term is select's decision, never a lane's success.
VERDICT_IF = "always() && needs.select.outputs.run == 'true'"
LANE_WITH = {"full-suite": {"report_issue": False}}
# Each lane's job that may write issues, and that job's exact condition.
REPORTERS = {"nightly-full-build.yml": (
    "tracker",
    "always() && github.ref == 'refs/heads/main' && github.repository == vars.PULP_PRIMARY_REPO "
    "&& format('{0}', inputs.report_issue) != 'false'")}
LANE_RESULT_OUTPUT = "${{ jobs.report.outputs.result }}"
VERDICT_ENV = {
    "SHA": "${{ github.sha }}",
    "RUN_URL": "${{ github.server_url }}/${{ github.repository }}/actions/runs/${{ github.run_id }}",
    "FULL_SUITE": "${{ needs.full-suite.result == 'success' && (needs.full-suite.outputs.result "
                  "|| 'no-result') || needs.full-suite.result }}",
}
VERDICT_RUN = """set -euo pipefail
status=0
python3 tools/ci/postsubmit.py verdict --sha "$SHA" --run-url "$RUN_URL" \\
  --lane "full-suite=${FULL_SUITE}" \\
  --out postsubmit-verdict.json || status=$?
{
  echo "## Postsubmit verdict for \\`${SHA}\\`"
  echo
  echo '```json'
  cat postsubmit-verdict.json 2>/dev/null || echo '(no verdict written)'
  echo '```'
} >> "$GITHUB_STEP_SUMMARY"
exit "$status"
"""
VERDICT_UPLOAD = {
    "name": "Upload verdict",
    "if": "always()",
    "uses": "actions/upload-artifact@v7.0.2",
    "with": {"name": postsubmit.VERDICT_ARTIFACT, "path": "postsubmit-verdict.json",
             "retention-days": 30, "if-no-files-found": "error"},
}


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


def lane_workflows(tier: dict) -> dict[str, dict]:
    return {lane: load(config["workflow"]) for lane, config in tier["lanes"].items()}


# --- Budget ------------------------------------------------------------------


class Unbounded(ValueError):
    """A job whose duration the lint cannot bound."""


def job_minutes(name: str, job: dict) -> int:
    """The longest a job can take: its timeout (GitHub's default when it sets
    none) times the number of waves its matrix runs in. Every job counts,
    whatever its `if:`."""
    timeout = job.get("timeout-minutes", DEFAULT_JOB_TIMEOUT)
    if not isinstance(timeout, int) or isinstance(timeout, bool):
        raise Unbounded(f"{name}: timeout-minutes {timeout!r} is not a number")
    matrix = (job.get("strategy") or {}).get("matrix")
    if matrix is None:
        return timeout
    if not isinstance(matrix, dict):
        raise Unbounded(f"{name}: matrix {matrix!r} is computed, so its size is unknown")
    size = 1
    for key, values in matrix.items():
        if key in {"include", "exclude"}:
            continue
        if not isinstance(values, list):
            raise Unbounded(f"{name}: matrix.{key} {values!r} is computed, so its size is unknown")
        size *= len(values)
    include = matrix.get("include") or []
    if not isinstance(include, list):
        raise Unbounded(f"{name}: matrix.include is computed, so its size is unknown")
    # An include can add a combination; excludes are not subtracted.
    size += len(include)
    parallel = (job.get("strategy") or {}).get("max-parallel", size)
    if not isinstance(parallel, int) or isinstance(parallel, bool) or parallel < 1:
        parallel = 1  # an unknown limit may serialize the matrix
    return math.ceil(size / parallel) * timeout


def longest_chain(jobs: dict, expand) -> int:
    """The longest path through ``jobs`` along `needs`, a job costing
    ``expand(name, job)`` minutes."""
    memo: dict[str, int] = {}

    def chain(name: str) -> int:
        if name not in memo:
            job = jobs[name]
            memo[name] = max((chain(need) for need in needs_of(job) if need in jobs), default=0) \
                + expand(name, job)
        return memo[name]
    return max((chain(name) for name in jobs), default=0)


def run_minutes(caller: dict, lanes: dict[str, dict]) -> int:
    """The queue allowance plus the longest chain of the caller's jobs, a
    lane call costing its called workflow's longest chain."""
    def expand(name: str, job: dict) -> int:
        if name in lanes:
            return longest_chain(lanes[name]["jobs"], job_minutes)
        return job_minutes(name, job)
    return QUEUE_ALLOWANCE + longest_chain(caller["jobs"], expand)


# --- Concurrency ---------------------------------------------------------------


def render(template, context: dict) -> str:
    """A concurrency group as GitHub renders it for ``context``. Each ${{ }}
    must be exactly one context name in ``context``; anything else raises."""
    def value(match: re.Match) -> str:
        key = match.group(1).strip()
        if key not in context:
            raise ValueError(f"cannot render {match.group(0)!r} exactly")
        return context[key]
    rendered = re.sub(r"\$\{\{(.*?)\}\}", value, str(template))
    if "${{" in rendered:
        raise ValueError(f"cannot render {template!r} exactly")
    return rendered.lower()  # GitHub compares group names case-insensitively


def workflow_group(workflow: dict):
    concurrency = workflow.get("concurrency")
    if concurrency is None:
        return None
    return concurrency.get("group") if isinstance(concurrency, dict) else concurrency


def context(workflow_name: str, event: str) -> dict:
    return {"github.workflow": workflow_name, "github.ref": "refs/heads/main",
            "github.repository": PRIMARY, "github.event_name": event}


def concurrency_problems(caller: dict, lanes: dict[str, dict]) -> list[str]:
    """Render each workflow-level group for every run that can hold it and
    require runs of different kinds never to share one."""
    problems = []
    holders: dict[str, set[str]] = {}

    def hold(kind: str, workflow: dict, name: str, events) -> None:
        group = workflow_group(workflow)
        if group is None:
            return
        for event in events:
            try:
                holders.setdefault(render(group, context(name, event)), set()).add(kind)
            except ValueError as exc:
                problems.append(f"{kind}: {exc}")

    caller_events = [e for e in triggers(caller)]
    hold("postsubmit", caller, caller["name"], caller_events)
    for lane, workflow in lanes.items():
        # A called workflow's github context is the caller's.
        hold(f"{lane} called", workflow, caller["name"], caller_events)
        hold(f"{lane} standalone", workflow, workflow["name"],
             [e for e in triggers(workflow) if e != "workflow_call"])
    for group, kinds in sorted(holders.items()):
        if len(kinds) > 1:
            problems.append(f"concurrency group {group!r} is shared by {sorted(kinds)}")
    concurrency = caller.get("concurrency")
    if not isinstance(concurrency, dict) or concurrency.get("cancel-in-progress") is not False:
        problems.append("postsubmit: cancel-in-progress is not false")
    return problems


# --- Exact contracts -------------------------------------------------------------


def contract_problems(caller: dict, lanes: dict[str, dict]) -> list[str]:
    problems = []
    jobs = caller["jobs"]

    def expect(where: str, actual, wanted) -> None:
        if actual != wanted:
            problems.append(f"{where}: {actual!r} is not exactly {wanted!r}")

    expect("select.if", str(jobs["select"].get("if", "")).strip(), SELECT_IF)
    for lane in lanes:
        expect(f"{lane}.if", str(jobs[lane].get("if", "")).strip(), LANE_IF)
        expect(f"{lane}.needs", needs_of(jobs[lane]), ["select"])
        expect(f"{lane}.with", jobs[lane].get("with"), LANE_WITH.get(lane))
        call = triggers(lanes[lane]).get("workflow_call") or {}
        expect(f"{lane} workflow_call.outputs.result",
               ((call.get("outputs") or {}).get("result") or {}).get("value"), LANE_RESULT_OUTPUT)
    verdict = jobs["verdict"]
    expect("verdict.if", str(verdict.get("if", "")).strip(), VERDICT_IF)
    expect("verdict.needs", sorted(needs_of(verdict)), sorted(["select", *lanes]))
    steps = verdict.get("steps") or []
    combine = [s for s in steps if s.get("id") == "verdict"]
    if len(combine) != 1:
        problems.append("verdict: no single step with id verdict")
    else:
        expect("verdict step run", combine[0].get("run"), VERDICT_RUN)
        expect("verdict step env", combine[0].get("env"), VERDICT_ENV)
        expect("verdict step if", combine[0].get("if"), None)
    uploads = [s for s in steps if str(s.get("uses", "")).startswith("actions/upload-artifact@")]
    expect("verdict upload steps", uploads, [VERDICT_UPLOAD])
    if steps and steps[-1] != VERDICT_UPLOAD:
        problems.append("verdict: the upload is not the last step")
    return problems


def permission_problems(caller: dict, lanes: dict[str, dict], tier: dict) -> list[str]:
    """Every job declares its permissions as a mapping; issues: write appears
    only on each lane's named reporter job and on the caller's call of that
    lane, which must grant what the called job declares. No workflow-level
    block grants issues: write. The reporter's own condition is exact."""
    problems = []
    allowed = {("postsubmit.yml", lane) for lane, config in tier["lanes"].items()
               if config["workflow"] in REPORTERS}
    for lane, config in tier["lanes"].items():
        if config["workflow"] in REPORTERS:
            allowed.add((config["workflow"], REPORTERS[config["workflow"]][0]))
    files = {"postsubmit.yml": caller, **{tier["lanes"][lane]["workflow"]: wf for lane, wf in lanes.items()}}
    for file, workflow in files.items():
        top = workflow.get("permissions")
        if not isinstance(top, dict) or top.get("issues", "none") != "none":
            problems.append(f"{file}: the workflow-level permissions are not a mapping without issues")
        for name, job in workflow["jobs"].items():
            block = job.get("permissions")
            if not isinstance(block, dict):
                problems.append(f"{file}/{name}: no explicit permissions mapping")
                continue
            if block.get("issues", "none") != "none" and (file, name) not in allowed:
                problems.append(f"{file}/{name}: issues: {block['issues']} outside the named reporter")
    for file, (name, condition) in REPORTERS.items():
        if file in files:
            reporter = files[file]["jobs"].get(name)
            if reporter is None:
                problems.append(f"{file}: no reporter job {name!r}")
            elif str(reporter.get("if", "")).strip() != condition:
                problems.append(f"{file}/{name}: condition is not exactly {condition!r}")
    return problems


class PostsubmitWorkflowTests(unittest.TestCase):
    def setUp(self):
        self.workflow = load("postsubmit.yml")
        self.jobs = self.workflow["jobs"]
        self.tier = postsubmit.load_tier()
        self.lanes = lane_workflows(self.tier)

    def test_triggers_are_main_pushes_a_backstop_cron_and_dispatch(self):
        on = triggers(self.workflow)
        self.assertEqual(set(on), {"push", "schedule", "workflow_dispatch"})
        self.assertEqual(on["push"], {"branches": ["main"]})
        # The tier never reports on a pull request or merge group, where it
        # could be mistaken for a gate.

    def test_conditions_inputs_and_verdict_wiring_are_exact(self):
        self.assertEqual(contract_problems(self.workflow, self.lanes), [])

    def test_rendered_concurrency_groups_never_collide(self):
        # false keeps the executing run and lets GitHub replace an older
        # pending run with the newest. A called workflow's group renders with
        # the caller's github context, so it must still differ from the
        # caller's group and from the lane's own run on main.
        self.assertEqual(concurrency_problems(self.workflow, self.lanes), [])

    def test_permissions_are_explicit_and_only_the_reporter_writes_issues(self):
        self.assertEqual(permission_problems(self.workflow, self.lanes, self.tier), [])

    def test_every_lane_is_a_call_of_a_callable_workflow(self):
        for lane, config in self.tier["lanes"].items():
            with self.subTest(lane=lane):
                job = self.jobs.get(lane)
                self.assertIsNotNone(job, f"postsubmit.yml has no job {lane!r}")
                self.assertEqual(job["uses"], f"./.github/workflows/{config['workflow']}")
                self.assertIn("workflow_call", triggers(self.lanes[lane]),
                              f"{config['workflow']} is not callable (no on: workflow_call)")

    def test_caller_grants_what_each_called_workflow_declares(self):
        rank = {"none": 0, "read": 1, "write": 2}
        for lane, called in self.lanes.items():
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

    def test_run_fits_under_the_stale_run_reaper(self):
        # Every job the run can start counts, whatever its condition and for
        # every event: a lane costs its longest needs chain, each matrix at
        # full size. The reaper cancels a run whose age in whole minutes is
        # above the cutoff (stale_run_reaper.py: `if age <= limit: continue`),
        # so a run that ends at the cutoff survives.
        self.assertLessEqual(run_minutes(self.workflow, self.lanes), reaper_cutoff())

    def test_no_job_can_be_mistaken_for_a_required_context(self):
        # The base health detector and the merge queue read required contexts
        # by name. A postsubmit job must never carry one.
        required = set(base_poison_detector.required_contexts())
        self.assertIn("macos", required)  # control: the contract was read
        names = {job.get("name", key) for key, job in self.jobs.items()}
        for workflow in self.lanes.values():
            names |= {job.get("name", key) for key, job in workflow["jobs"].items()}
        self.assertFalse(names & required, names & required)


class NegativeControlTests(unittest.TestCase):
    """Each bypass the checks exist for, applied to a copy of the real
    workflows, must be caught."""

    def setUp(self):
        self.workflow = load("postsubmit.yml")
        self.tier = postsubmit.load_tier()
        self.lanes = lane_workflows(self.tier)
        self.cutoff = reaper_cutoff()

    def caller_with(self, job: str, key: str, value) -> dict:
        workflow = copy.deepcopy(self.workflow)
        workflow["jobs"][job][key] = value
        return workflow

    def nightly_with(self, mutate) -> dict:
        lanes = copy.deepcopy(self.lanes)
        mutate(lanes["full-suite"])
        return lanes

    # Conditions and wiring.

    def test_a_disjunct_cannot_override_a_guard(self):
        for job, value in (
                ("select", SELECT_IF + " || github.event_name == 'workflow_dispatch'"),
                ("select", "(" + SELECT_IF + ") || true"),
                ("full-suite", LANE_IF + " || always()"),
                ("verdict", VERDICT_IF + " || true")):
            with self.subTest(job=job, value=value):
                self.assertTrue(contract_problems(self.caller_with(job, "if", value), self.lanes))

    def test_the_verdict_has_no_success_gate(self):
        for value in ("success() && needs.select.outputs.run == 'true'",
                      "always() && needs.select.outputs.run == 'true' && needs.full-suite.result == 'success'",
                      "needs.select.outputs.run == 'true'"):
            with self.subTest(value=value):
                self.assertTrue(contract_problems(self.caller_with("verdict", "if", value), self.lanes))

    def test_the_verdict_step_is_exact(self):
        def with_step(**changes) -> dict:
            workflow = copy.deepcopy(self.workflow)
            step = next(s for s in workflow["jobs"]["verdict"]["steps"] if s.get("id") == "verdict")
            step.update(changes)
            return workflow
        for name, workflow in {
                "returns success without the output": with_step(env={**VERDICT_ENV, "FULL_SUITE": (
                    "${{ needs.full-suite.result == 'success' && 'success' "
                    "|| (needs.full-suite.outputs.result || 'no-result') }}")}),
                "text holds the expression": with_step(env={**VERDICT_ENV, "FULL_SUITE": (
                    "success # " + VERDICT_ENV["FULL_SUITE"])}),
                "command ignores the lane": with_step(run=VERDICT_RUN.replace(
                    '--lane "full-suite=${FULL_SUITE}"', '--lane "full-suite=success"')),
                "command swallows the exit": with_step(run=VERDICT_RUN.replace('exit "$status"', "exit 0")),
                "step is skippable": with_step(**{"if": "success()"}),
        }.items():
            with self.subTest(name=name):
                self.assertTrue(contract_problems(workflow, self.lanes))
        upload = copy.deepcopy(self.workflow)
        upload["jobs"]["verdict"]["steps"][-1]["if"] = "success()"
        self.assertTrue(contract_problems(upload, self.lanes))

    def test_the_lane_result_output_is_exact(self):
        lanes = self.nightly_with(lambda wf: triggers(wf)["workflow_call"]["outputs"]["result"].update(
            value="${{ jobs.report.outputs.result || 'success' }}"))
        self.assertTrue(contract_problems(self.workflow, lanes))

    def test_the_lane_inputs_are_exact(self):
        for value in ({"report_issue": "${{ github.event_name != 'push' }}"}, {}, {"report_issue": True}):
            with self.subTest(value=value):
                self.assertTrue(contract_problems(self.caller_with("full-suite", "with", value), self.lanes))

    # Concurrency.

    def test_rendered_groups_that_collide_are_caught(self):
        def caller_group(group):
            workflow = copy.deepcopy(self.workflow)
            workflow["concurrency"]["group"] = group
            return workflow

        def lane_group(group):
            return self.nightly_with(lambda wf: wf["concurrency"].update(group=group))
        for name, caller, lanes in (
                # Different templates, one rendered name (GitHub ignores case).
                ("caller name vs workflow name", self.workflow, lane_group("${{ github.workflow }}-${{ github.ref }}")),
                ("literal caller name", self.workflow, lane_group("postsubmit-${{ github.ref }}")),
                # Same render for the called and the standalone lane.
                ("no workflow in lane group", self.workflow, lane_group("nightly-full-suite-${{ github.ref }}")),
                ("caller takes the lane's", caller_group("Postsubmit-full-suite-refs/heads/main"), self.lanes),
                ("unrenderable", caller_group("postsubmit-${{ github.head_ref || github.ref }}"), self.lanes)):
            with self.subTest(name=name):
                self.assertTrue(concurrency_problems(caller, lanes))
        cancelling = copy.deepcopy(self.workflow)
        cancelling["concurrency"]["cancel-in-progress"] = True
        self.assertTrue(concurrency_problems(cancelling, self.lanes))

    # Permissions.

    def test_issue_writes_outside_the_reporter_are_caught(self):
        for name, lanes in (
                ("report job writes", self.nightly_with(
                    lambda wf: wf["jobs"]["report"]["permissions"].update(issues="write"))),
                ("workflow level writes", self.nightly_with(
                    lambda wf: wf["permissions"].update(issues="write"))),
                ("a job without its own block", self.nightly_with(
                    lambda wf: wf["jobs"]["full-build"].pop("permissions"))),
                ("write-all", self.nightly_with(
                    lambda wf: wf["jobs"]["full-build"].update(permissions="write-all"))),
                ("reporter condition opened", self.nightly_with(
                    lambda wf: wf["jobs"]["tracker"].update(
                        **{"if": REPORTERS["nightly-full-build.yml"][1] + " || github.event_name == 'push'"})))):
            with self.subTest(name=name):
                self.assertTrue(permission_problems(self.workflow, lanes, self.tier))
        select = self.caller_with("select", "permissions", {"contents": "read", "issues": "write"})
        self.assertTrue(permission_problems(select, self.lanes, self.tier))

    # Budget: every job counts, whatever its condition.

    def late_job(self, condition: str, **extra) -> dict:
        def add(wf):
            wf["jobs"]["late"] = {"needs": "report", "if": condition, "runs-on": "ubuntu-latest",
                                  "timeout-minutes": 60, "steps": [{"run": "true"}], **extra}
        return self.nightly_with(add)

    def assert_over(self, caller: dict, lanes: dict) -> None:
        self.assertGreater(run_minutes(caller, lanes), self.cutoff)

    def test_a_short_circuit_operand_is_counted(self):
        self.assert_over(self.workflow, self.late_job("always() && !((github.event_name == 'schedule' || 'yes') == true)"))

    def test_an_expression_valued_input_is_counted(self):
        caller = self.caller_with("full-suite", "with", {"report_issue": "${{ github.event_name != 'push' }}"})
        self.assert_over(caller, self.late_job("always() && format('{0}', inputs.report_issue) == 'true'"))

    def test_a_typed_default_is_counted(self):
        lanes = self.late_job("inputs.quiet != true")
        triggers(lanes["full-suite"])["workflow_call"]["inputs"]["quiet"] = {"type": "boolean", "default": True}
        self.assert_over(self.workflow, lanes)

    def test_schedule_only_and_dispatch_only_jobs_are_counted(self):
        for event in ("schedule", "workflow_dispatch"):
            with self.subTest(event=event):
                self.assert_over(self.workflow, self.late_job(f"github.event_name == '{event}'"))

    def test_a_serialized_matrix_is_counted_per_wave(self):
        lanes = self.nightly_with(lambda wf: wf["jobs"]["full-build"]["strategy"].update({"max-parallel": 1}))
        self.assertEqual(longest_chain(lanes["full-suite"]["jobs"], job_minutes),
                         2 * 216 + 8 + 5)
        self.assert_over(self.workflow, lanes)

    def test_an_unbounded_job_fails(self):
        for name, mutate in (
                ("computed matrix", lambda wf: wf["jobs"]["full-build"]["strategy"].update(
                    matrix="${{ fromJSON(needs.plan.outputs.matrix) }}")),
                ("computed axis", lambda wf: wf["jobs"]["full-build"]["strategy"]["matrix"].update(
                    shard="${{ fromJSON('[1,2,3]') }}")),
                ("computed timeout", lambda wf: wf["jobs"]["report"].update(
                    **{"timeout-minutes": "${{ inputs.minutes }}"}))):
            with self.subTest(name=name), self.assertRaises(Unbounded):
                run_minutes(self.workflow, self.nightly_with(mutate))

    def test_a_job_without_a_timeout_costs_the_default(self):
        lanes = self.nightly_with(lambda wf: wf["jobs"]["tracker"].pop("timeout-minutes"))
        self.assertEqual(longest_chain(lanes["full-suite"]["jobs"], job_minutes), 216 + 8 + DEFAULT_JOB_TIMEOUT)

    def test_the_real_budget_counts_the_skipped_tracker(self):
        # The tracker is off for a postsubmit call but still counted.
        self.assertEqual(run_minutes(self.workflow, self.lanes), QUEUE_ALLOWANCE + 3 + (216 + 8 + 5) + 3)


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

    def last(self, runs: list[dict], artifacts: dict[int, list[dict]], current=None, workflow_path=None,
             sha=None):
        def fetch(path: str) -> dict:
            if path.endswith("/actions/workflows/postsubmit.yml"):
                return {"id": WORKFLOW_ID, "path": workflow_path or postsubmit.WORKFLOW_PATH}
            if "/actions/workflows/postsubmit.yml/runs" in path:
                return {"workflow_runs": runs}
            match = re.search(r"/actions/runs/(\d+)/artifacts", path)
            if match:
                return {"artifacts": artifacts.get(int(match.group(1)), [])}
            raise AssertionError(path)
        return postsubmit.last_tested(fetch, REPO, current, sha=sha)[0]

    def test_the_newest_green_run_with_a_verdict_is_the_evidence(self):
        older = run_payload(1, "2026-12-14T08:00:00Z")
        newer = run_payload(2, "2026-12-14T09:00:00Z")
        found = self.last([older, newer], {1: [artifact_payload(older)], 2: [artifact_payload(newer)]})
        self.assertEqual(found, {"sha": "sha2", "started_at": "2026-12-14T09:00:00Z", "run_id": 2,
                                 "head_attempt": "none"})

    def test_a_red_retest_of_a_green_commit_is_the_latest_attempt(self):
        # Run 1 tested X green; run 2, a manual retest of X, went red. The
        # baseline stays run 1, but the latest attempt at X is red, so select
        # tests X again instead of skipping it.
        green = run_payload(1, "2026-12-14T08:00:00Z", head_sha="X")
        red = run_payload(2, "2026-12-14T09:00:00Z", head_sha="X", conclusion="failure",
                          event="workflow_dispatch")
        found = self.last([red, green], {1: [artifact_payload(green)], 2: [artifact_payload(red)]}, sha="X")
        self.assertEqual((found["run_id"], found["head_attempt"]), (1, "red"))
        self.assertTrue(postsubmit.select("schedule", "X", "2026-12-14T10:00:00Z", found, None,
                                          {"min_merges": 20, "max_hours": 6})[0])
        cancelled = run_payload(2, "2026-12-14T09:00:00Z", head_sha="X", conclusion="cancelled")
        self.assertEqual(self.last([cancelled, green], {1: [artifact_payload(green)]}, sha="X")["head_attempt"],
                         "red")
        # Then a green retest makes it green again.
        again = run_payload(3, "2026-12-14T10:00:00Z", head_sha="X")
        found = self.last([again, red, green], {1: [artifact_payload(green)], 3: [artifact_payload(again)]},
                          sha="X")
        self.assertEqual((found["run_id"], found["head_attempt"]), (3, "green"))
        self.assertFalse(postsubmit.select("schedule", "X", "2026-12-15T10:00:00Z", found, None,
                                           {"min_merges": 20, "max_hours": 6})[0])

    def test_a_run_that_decided_not_to_test_is_not_an_attempt(self):
        tested = run_payload(1, "2026-12-14T08:00:00Z", head_sha="X")
        skipped = run_payload(2, "2026-12-14T09:00:00Z", head_sha="X")
        self.assertEqual(self.last([skipped, tested], {1: [artifact_payload(tested)]}, sha="X")["head_attempt"],
                         "green")
        other = run_payload(3, "2026-12-14T09:30:00Z", head_sha="Y", conclusion="failure")
        self.assertEqual(self.last([other, tested], {1: [artifact_payload(tested)]}, sha="X")["head_attempt"],
                         "green")
        fork = run_payload(4, "2026-12-14T09:40:00Z", head_sha="X", conclusion="failure",
                           head_repository={"id": 9, "full_name": "someone/pulp"})
        self.assertEqual(self.last([fork, tested], {1: [artifact_payload(tested)]}, sha="X")["head_attempt"],
                         "green")

    def test_an_ambiguous_latest_attempt_means_test(self):
        tested = run_payload(1, "2026-12-14T08:00:00Z", head_sha="X")
        self.assertIsNone(self.last([tested], {1: [artifact_payload(tested), artifact_payload(tested)]},
                                    sha="X"))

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
                                                  "--sha", "X", "--out", str(out)]), 0)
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
        self.assertIn('--sha "$SHA"', run)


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

    def test_a_commit_whose_latest_attempt_is_green_is_not_retested(self):
        green = {**self.LAST, "head_attempt": "green"}
        self.assertFalse(self.select("base", now="2026-12-15T12:00:00Z", last=green))

    def test_a_commit_whose_latest_attempt_is_red_is_retested(self):
        # Even when the cadence baseline is a green run of the same commit.
        for attempt in ("red", "ambiguous"):
            with self.subTest(attempt=attempt):
                self.assertTrue(self.select("base", now="2026-12-14T10:30:00Z",
                                            last={**self.LAST, "head_attempt": attempt},
                                            compare={"status": "identical", "commits": [], "total_commits": 0}))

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
