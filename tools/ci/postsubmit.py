#!/usr/bin/env python3
"""Judge postsubmit runs on main (.github/workflows/postsubmit.yml).

The postsubmit tier runs the lanes the per-PR gate leaves out on a tip of
main. It never blocks merging: it measures main after the fact and
uploads its verdict as an advisory artifact. Nothing consumes that verdict yet.

Three subcommands:

``last-run``
    Read two facts from this workflow's own runs (``.github/workflows/
    postsubmit.yml``) on ``main`` of this repository, started by push,
    schedule or dispatch. Runs of other workflows, runs from a fork and runs
    on other branches are never evidence.

    The cadence baseline is the newest run that concluded ``success`` and
    uploaded its own ``postsubmit-verdict`` artifact: the last green test. A
    run whose verdict was not green concludes ``failure``.

    The head attempt is the outcome of the latest completed attempt at this
    commit: ``green`` (it concluded ``success`` with a verdict), ``red`` (it
    did not conclude ``success``), or ``none``. A green run with no verdict
    decided not to test and is passed over. It is read separately, so a
    failed retest of a commit is not hidden by an older green run of it.

    Missing or ambiguous evidence (no baseline among the newest few, two
    verdict artifacts, a failed lookup) writes nothing, and ``select`` then
    tests the commit.

``select``
    Decide whether this run executes the tier. A run is cheap to start and
    expensive to execute, so a push to main starts one and this decides. It
    skips a commit whose latest attempt is green and tests one whose latest
    attempt is red. Otherwise it executes when either ``max_hours`` have
    passed since the baseline run started or at least ``min_merges`` merges
    have landed since its commit (first-parent count). With no baseline, it
    executes. A manual dispatch always does,
    without reading any history. The workflow's concurrency means no other run
    is executing when this decides.

``verdict``
    Combine the lane results into one verdict and write it as JSON. Every
    gating lane must be ``success``. A lane that was ``skipped`` or
    ``cancelled`` did not run, so it is not green.

Usage:

    postsubmit.py last-run --repo <owner/name> --run-id <this run> --sha <sha> --out last.json
    postsubmit.py select --event push --sha <sha> --now <iso> \\
        [--last-run last.json --compare compare.json]
    postsubmit.py verdict --sha <sha> --run-url <url> --lane full-suite=success \\
        --lane sanitizers=failure --out postsubmit-verdict.json
"""
from __future__ import annotations

import argparse
import datetime
import json
import pathlib
import os
import subprocess
import sys
import time
from typing import Callable

SCHEMA_VERSION = 1
ROOT = pathlib.Path(__file__).resolve().parents[2]
TIER_CONFIG = ROOT / "tools" / "ci" / "postsubmit_tier.json"
WORKFLOW_PATH = ".github/workflows/postsubmit.yml"
VERDICT_ARTIFACT = "postsubmit-verdict"
# The events that start this workflow on main. A pull_request or
# workflow_run event never produces evidence, even if a future edit adds one.
EVIDENCE_EVENTS = frozenset({"push", "schedule", "workflow_dispatch"})
# Runs that decided not to test upload no verdict, so the walk passes over
# them. The bound keeps the lookup within a few dozen API calls.
MAX_CANDIDATE_RUNS = 25
# The select job has 3 minutes. A lookup that has not finished by this many
# seconds gives up, and select tests, rather than letting the job time out
# and skip the suite.
LOOKUP_DEADLINE_SECONDS = 75
GH_CALL_TIMEOUT_SECONDS = 15

def load_tier(path: pathlib.Path = TIER_CONFIG) -> dict:
    tier = json.loads(path.read_text(encoding="utf-8"))
    if tier.get("schema_version") != SCHEMA_VERSION:
        raise ValueError(f"{path}: unsupported schema_version {tier.get('schema_version')!r}")
    lanes = tier.get("lanes")
    if not isinstance(lanes, dict) or not lanes:
        raise ValueError(f"{path}: 'lanes' must be a non-empty object")
    for name, lane in lanes.items():
        if not isinstance(lane, dict) or not isinstance(lane.get("gates"), bool):
            raise ValueError(f"{path}: lane {name!r} needs a boolean 'gates'")
    cadence = tier.get("cadence")
    if not isinstance(cadence, dict) or not all(
            isinstance(cadence.get(key), int) and cadence[key] > 0 for key in ("min_merges", "max_hours")):
        raise ValueError(f"{path}: 'cadence' needs positive integers 'min_merges' and 'max_hours'")
    if not any(lane["gates"] for lane in lanes.values()):
        # With nothing gating, every verdict would be vacuously green.
        raise ValueError(f"{path}: at least one lane must gate the verdict")
    return tier


def first_parent_merges(compare: dict, head: str, base: str) -> int | None:
    """Merge commits (two or more parents) on head's first-parent chain back to ``base``.

    None when the payload cannot answer: the base is not an ancestor, or the
    commit list was truncated (GitHub returns at most 250).
    """
    if compare.get("status") not in {"ahead", "identical"}:
        return None
    commits = compare.get("commits") or []
    if len(commits) < int(compare.get("total_commits") or 0):
        return None
    parents = {c.get("sha"): [p.get("sha") for p in c.get("parents") or []] for c in commits}
    count, cursor = 0, head
    while cursor != base:
        if cursor not in parents or not parents[cursor]:
            return None
        if len(parents[cursor]) >= 2:
            count += 1
        cursor = parents[cursor][0]
    return count


def eligible_runs(runs: dict, repo: str, workflow_id: int | None,
                  current_run_id: int | None = None, any_conclusion: bool = False) -> list[dict]:
    """The runs that can stand as evidence, newest first.

    ``runs`` is a ``GET /repos/{repo}/actions/workflows/{file}/runs`` payload
    and ``workflow_id`` that workflow's id. A run qualifies only when it is a
    run of this workflow file, on this repository's ``main`` (not a fork's
    branch of the same name), from a push, schedule or dispatch, completed,
    and (unless ``any_conclusion``) concluded ``success``.
    """
    keep = []
    for run in runs.get("workflow_runs") or []:
        head_repo = run.get("head_repository") or {}
        base_repo = run.get("repository") or {}
        if (run.get("path") == WORKFLOW_PATH
                and workflow_id is not None and run.get("workflow_id") == workflow_id
                and run.get("event") in EVIDENCE_EVENTS
                and run.get("head_branch") == "main"
                and head_repo.get("full_name") == repo
                and base_repo.get("full_name") == repo
                and run.get("status") == "completed"
                and (any_conclusion or run.get("conclusion") == "success")
                and run.get("id") != current_run_id
                and run.get("head_sha") and run.get("run_started_at")):
            keep.append(run)
    return sorted(keep, key=lambda run: run["run_started_at"], reverse=True)


def verdict_artifact(run: dict, artifacts: dict) -> tuple[str, dict | None]:
    """The run's own verdict artifact: ("found", artifact), ("none", None) or
    ("ambiguous", None). ``artifacts`` is that run's
    ``GET /repos/{repo}/actions/runs/{id}/artifacts`` payload."""
    named = [a for a in artifacts.get("artifacts") or [] if a.get("name") == VERDICT_ARTIFACT]
    if not named:
        return "none", None
    if len(named) > 1:
        return "ambiguous", None
    artifact = named[0]
    producer = artifact.get("workflow_run") or {}
    head_repo = run.get("head_repository") or {}
    if (artifact.get("expired") is not False
            or producer.get("id") != run.get("id")
            or producer.get("head_sha") != run.get("head_sha")
            or producer.get("head_branch") != "main"
            or producer.get("head_repository_id") != head_repo.get("id")):
        return "ambiguous", None
    return "found", artifact


def last_tested(fetch: Callable[[str], dict], repo: str, current_run_id: int | None,
                limit: int = MAX_CANDIDATE_RUNS, deadline: float = LOOKUP_DEADLINE_SECONDS,
                clock: Callable[[], float] = time.monotonic,
                sha: str | None = None) -> tuple[dict | None, str]:
    """``{"sha", "started_at", "run_id", "head_attempt"}``: the cadence
    baseline and, when ``sha`` is given, the outcome of the latest completed
    attempt at ``sha``. None with the reason when there is no baseline or the
    evidence is ambiguous. ``fetch`` takes an API path and returns its JSON.
    Past ``deadline`` seconds the lookup gives up with None."""
    stop = clock() + deadline
    raw_fetch = fetch

    def fetch(path: str) -> dict:
        if clock() >= stop:
            raise TimeoutError(f"history lookup passed its {deadline:g} s deadline")
        return raw_fetch(path)

    try:
        return _last_tested(fetch, repo, current_run_id, limit, sha)
    except TimeoutError as exc:
        return None, str(exc)


def head_attempt(fetch: Callable[[str], dict], repo: str, workflow_id: int | None, sha: str,
                 current_run_id: int | None, limit: int = MAX_CANDIDATE_RUNS) -> str:
    """"green", "red", "none" or "ambiguous" for the latest completed attempt at ``sha``."""
    workflow_file = WORKFLOW_PATH.rsplit("/", 1)[1]
    runs = fetch(f"repos/{repo}/actions/workflows/{workflow_file}/runs"
                 f"?branch=main&head_sha={sha}&status=completed&exclude_pull_requests=true&per_page=50")
    attempts = [run for run in eligible_runs(runs, repo, workflow_id, current_run_id, any_conclusion=True)
                if run["head_sha"] == sha]
    for run in attempts[:limit]:
        if run.get("conclusion") != "success":
            return "red"
        state, _ = verdict_artifact(run, fetch(
            f"repos/{repo}/actions/runs/{run['id']}/artifacts?name={VERDICT_ARTIFACT}&per_page=10"))
        if state == "found":
            return "green"
        if state == "ambiguous":
            return "ambiguous"
        # A green run without a verdict decided not to test; look further back.
    return "none"


def _last_tested(fetch: Callable[[str], dict], repo: str, current_run_id: int | None,
                 limit: int, sha: str | None = None) -> tuple[dict | None, str]:
    workflow_file = WORKFLOW_PATH.rsplit("/", 1)[1]
    workflow = fetch(f"repos/{repo}/actions/workflows/{workflow_file}")
    if workflow.get("path") != WORKFLOW_PATH:
        return None, f"workflow {workflow_file} resolves to {workflow.get('path')!r}"
    runs = fetch(f"repos/{repo}/actions/workflows/{workflow_file}/runs"
                 "?branch=main&status=success&exclude_pull_requests=true&per_page=50")
    for run in eligible_runs(runs, repo, workflow.get("id"), current_run_id)[:limit]:
        state, _ = verdict_artifact(run, fetch(
            f"repos/{repo}/actions/runs/{run['id']}/artifacts?name={VERDICT_ARTIFACT}&per_page=10"))
        if state == "ambiguous":
            return None, f"run {run['id']} has ambiguous verdict evidence"
        if state == "found":
            attempt = "none" if sha is None else head_attempt(
                fetch, repo, workflow.get("id"), sha, current_run_id, limit)
            if attempt == "ambiguous":
                return None, f"the latest attempt at {sha} has ambiguous verdict evidence"
            return {"sha": run["head_sha"], "started_at": run["run_started_at"], "run_id": run["id"],
                    "head_attempt": attempt}, f"baseline run {run['id']}, latest attempt at this commit {attempt}"
    return None, f"no green run with a verdict among the newest {limit} eligible runs"


def _gh_fetch(path: str) -> dict:
    out = subprocess.run(["gh", "api", path], check=True, capture_output=True, text=True, encoding="utf-8",
                         timeout=GH_CALL_TIMEOUT_SECONDS)
    return json.loads(out.stdout)


def _parse_time(value: str) -> datetime.datetime:
    return datetime.datetime.fromisoformat(value.replace("Z", "+00:00"))


def select(event: str, sha: str, now: str, last_run: dict | None, compare: dict | None,
           cadence: dict) -> tuple[bool, str]:
    if event == "workflow_dispatch":
        return True, "manual dispatch"
    if not last_run or not last_run.get("sha"):
        return True, "no earlier tested run"
    attempt = last_run.get("head_attempt", "none")
    if attempt == "green":
        return False, f"the latest attempt at {sha} is green"
    if attempt != "none":
        return True, f"the latest attempt at {sha} is {attempt}; testing again"
    hours = (_parse_time(now) - _parse_time(last_run["started_at"])).total_seconds() / 3600
    if hours >= cadence["max_hours"]:
        return True, f"{hours:.1f} h since the last tested run started (>= {cadence['max_hours']})"
    merges = first_parent_merges(compare or {}, sha, last_run["sha"])
    if merges is None:
        return True, f"cannot count the merges since {last_run['sha']}; testing"
    if merges >= cadence["min_merges"]:
        return True, f"{merges} merges since {last_run['sha']} (>= {cadence['min_merges']})"
    return False, (f"covered: {merges} merges and {hours:.1f} h since {last_run['sha']} "
                   f"(runs at {cadence['min_merges']} merges or {cadence['max_hours']} h)")


def verdict(sha: str, run_url: str, lanes: dict[str, str], tier: dict) -> dict:
    configured = tier["lanes"]
    unknown = sorted(set(lanes) - set(configured))
    missing = sorted(set(configured) - set(lanes))
    if unknown or missing:
        raise ValueError(f"lane results do not match the tier: unknown={unknown} missing={missing}")
    gating = {name: lanes[name] for name, lane in configured.items() if lane["gates"]}
    red = sorted(name for name, result in gating.items() if result != "success")
    return {
        "schema_version": SCHEMA_VERSION,
        "sha": sha,
        "run_url": run_url,
        "lanes": {name: {"result": lanes[name], "gates": configured[name]["gates"]} for name in sorted(lanes)},
        "green": not red,
        "not_green": red,
    }


def _parse_lane(value: str) -> tuple[str, str]:
    name, sep, result = value.partition("=")
    if not sep or not name:
        raise argparse.ArgumentTypeError(f"expected NAME=RESULT, got {value!r}")
    return name, result


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)

    sel = sub.add_parser("select")
    sel.add_argument("--event", required=True)
    sel.add_argument("--sha", required=True)
    sel.add_argument("--now", required=True, help="ISO-8601 time of this decision")
    sel.add_argument("--last-run", type=pathlib.Path, help='{"sha": ..., "started_at": ...} of the last tested run')
    sel.add_argument("--compare", type=pathlib.Path, help="compare/{last_sha}...{sha} payload")
    sel.add_argument("--tier", type=pathlib.Path, default=TIER_CONFIG)

    last = sub.add_parser("last-run")
    last.add_argument("--repo", required=True)
    last.add_argument("--run-id", type=int, required=True, help="this run, never its own evidence")
    last.add_argument("--sha", required=True, help="this run's commit, for its latest attempt")
    last.add_argument("--out", type=pathlib.Path, required=True)

    ver = sub.add_parser("verdict")
    ver.add_argument("--sha", required=True)
    ver.add_argument("--run-url", required=True)
    ver.add_argument("--lane", action="append", type=_parse_lane, default=[], required=True)
    ver.add_argument("--tier", type=pathlib.Path, default=TIER_CONFIG)
    ver.add_argument("--out", type=pathlib.Path, required=True)

    args = parser.parse_args(argv)

    if args.command == "last-run":
        # Never fails the job: no evidence means select tests the commit.
        try:
            found, reason = last_tested(_gh_fetch, args.repo, args.run_id, sha=args.sha)
        except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as exc:
            found, reason = None, f"history lookup failed: {exc}"
        if found:
            # Written whole or not at all: a killed job never leaves half a file.
            partial = args.out.with_name(args.out.name + ".partial")
            partial.write_text(json.dumps(found) + "\n", encoding="utf-8")
            os.replace(partial, args.out)
        print(f"last-run: {reason}", file=sys.stderr)
        return 0

    if args.command == "select":
        def read(path: pathlib.Path | None) -> dict | None:
            return json.loads(path.read_text(encoding="utf-8")) if path else None
        try:
            run, reason = select(args.event, args.sha, args.now, read(args.last_run), read(args.compare),
                                 load_tier(args.tier)["cadence"])
        except (OSError, ValueError, KeyError) as exc:
            print(f"select: {exc}", file=sys.stderr)
            return 2
        print(f"run={'true' if run else 'false'}")
        print(f"reason={reason}")
        return 0

    lanes = dict(args.lane)
    if len(lanes) != len(args.lane):
        print("verdict: a lane was given twice", file=sys.stderr)
        return 2
    try:
        result = verdict(args.sha, args.run_url, lanes, load_tier(args.tier))
    except ValueError as exc:
        print(f"verdict: {exc}", file=sys.stderr)
        return 2
    args.out.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(json.dumps(result, indent=2, sort_keys=True))
    return 0 if result["green"] else 1


if __name__ == "__main__":
    sys.exit(main())
