#!/usr/bin/env python3
"""Judge postsubmit runs on main (.github/workflows/postsubmit.yml).

The postsubmit tier runs the lanes the per-PR gate leaves out on a tip of
main. It never blocks merging: it measures main after the fact,
and its verdict is what a later stable ref advances on.

One subcommand:

``verdict``
    Combine the lane results into one verdict and write it as JSON. Every
    gating lane must be ``success``. A lane that was ``skipped`` or
    ``cancelled`` did not run, so it is not green.

Usage:

    postsubmit.py verdict --sha <sha> --run-url <url> --lane full-suite=success \\
        --lane sanitizers=failure --out postsubmit-verdict.json
"""
from __future__ import annotations

import argparse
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
    if not any(lane["gates"] for lane in lanes.values()):
        # With nothing gating, every verdict would be vacuously green.
        raise ValueError(f"{path}: at least one lane must gate the verdict")
    return tier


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

    ver = sub.add_parser("verdict")
    ver.add_argument("--sha", required=True)
    ver.add_argument("--run-url", required=True)
    ver.add_argument("--lane", action="append", type=_parse_lane, default=[], required=True)
    ver.add_argument("--tier", type=pathlib.Path, default=TIER_CONFIG)
    ver.add_argument("--out", type=pathlib.Path, required=True)

    args = parser.parse_args(argv)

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
