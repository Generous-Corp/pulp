#!/usr/bin/env python3
"""Say whether the nightly full build has gone quiet.

The nightly full build is the only run of every label the per-PR gate
excludes. If it is cancelled every night, or the schedule stops firing, nothing
else notices. This reads the workflow's recent runs and reports ``stale`` when
the newest successful run is older than the allowed age (default 36 hours), or
when no successful run is listed at all.

Input is the JSON of ``actions/workflows/<file>/runs`` (``workflow_runs``
list). A run counts only if ``conclusion == "success"``; its age is measured
from ``updated_at``.
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import sys

DEFAULT_MAX_AGE_HOURS = 36.0


def _parse(stamp: str) -> dt.datetime:
    return dt.datetime.strptime(stamp, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=dt.timezone.utc)


def evaluate(runs: list[dict], now: dt.datetime, max_age_hours: float = DEFAULT_MAX_AGE_HOURS) -> dict:
    successes = [r for r in runs if r.get("conclusion") == "success" and r.get("updated_at")]
    recent = runs[:30]
    cancelled = sum(1 for r in recent if r.get("conclusion") == "cancelled")
    if not successes:
        return {
            "stale": True,
            "last_success": None,
            "age_hours": None,
            "cancelled_recent": cancelled,
            "examined": len(recent),
            "reason": f"no successful run among the {len(runs)} listed",
        }
    newest = max(successes, key=lambda r: _parse(r["updated_at"]))
    age = (now - _parse(newest["updated_at"])).total_seconds() / 3600.0
    return {
        "stale": age > max_age_hours,
        "last_success": newest["updated_at"],
        "last_success_url": newest.get("html_url"),
        "age_hours": round(age, 1),
        "cancelled_recent": cancelled,
        "examined": len(recent),
        "reason": f"last success {age:.1f} h ago (limit {max_age_hours:g} h)",
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("runs_json", help="file holding the workflow runs API response")
    parser.add_argument("--max-age-hours", type=float, default=DEFAULT_MAX_AGE_HOURS)
    parser.add_argument("--now", help="override the current time (UTC, YYYY-MM-DDTHH:MM:SSZ)")
    args = parser.parse_args(argv)
    with open(args.runs_json, encoding="utf-8") as handle:
        data = json.load(handle)
    runs = data["workflow_runs"] if isinstance(data, dict) else data
    now = _parse(args.now) if args.now else dt.datetime.now(dt.timezone.utc)
    print(json.dumps(evaluate(runs, now, args.max_age_hours)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
