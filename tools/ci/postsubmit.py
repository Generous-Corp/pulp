#!/usr/bin/env python3
"""Judge postsubmit runs on main (.github/workflows/postsubmit.yml).

The postsubmit tier runs the lanes the per-PR gate leaves out on a tip of
main. It never blocks merging: it measures main after the fact,
and its verdict is what a later stable ref advances on.

Two subcommands:

``select``
    Decide whether this run executes the tier. A run is cheap to start and
    expensive to execute, so a push to main starts one and this decides. It
    executes when the commit is not the last tested one and either
    ``max_hours`` have passed since the last tested run started or at least
    ``min_merges`` merges have landed since its commit (first-parent count).
    With no earlier tested run, it executes. A manual dispatch always does.
    The last tested run is the newest one that uploaded a verdict: the
    workflow's concurrency means no other run is executing when this decides.

``verdict``
    Combine the lane results into one verdict and write it as JSON. Every
    gating lane must be ``success``. A lane that was ``skipped`` or
    ``cancelled`` did not run, so it is not green.

Usage:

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
import sys

SCHEMA_VERSION = 1
ROOT = pathlib.Path(__file__).resolve().parents[2]
TIER_CONFIG = ROOT / "tools" / "ci" / "postsubmit_tier.json"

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


def _parse_time(value: str) -> datetime.datetime:
    return datetime.datetime.fromisoformat(value.replace("Z", "+00:00"))


def select(event: str, sha: str, now: str, last_run: dict | None, compare: dict | None,
           cadence: dict) -> tuple[bool, str]:
    if event == "workflow_dispatch":
        return True, "manual dispatch"
    if not last_run or not last_run.get("sha"):
        return True, "no earlier tested run"
    if last_run["sha"] == sha:
        return False, f"{sha} is already the last tested commit"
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

    ver = sub.add_parser("verdict")
    ver.add_argument("--sha", required=True)
    ver.add_argument("--run-url", required=True)
    ver.add_argument("--lane", action="append", type=_parse_lane, default=[], required=True)
    ver.add_argument("--tier", type=pathlib.Path, default=TIER_CONFIG)
    ver.add_argument("--out", type=pathlib.Path, required=True)

    args = parser.parse_args(argv)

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
