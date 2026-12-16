#!/usr/bin/env python3
"""Find the exact build.yml run a dispatch started, by its correlation id.

`gh workflow run` does not say which run it created, and a push, a person or a
second dispatch can start a run in the same second. The dispatch therefore
passes a unique `correlation_id` input, and build.yml's `dispatch-correlation`
job has a step named `dispatch-correlation <id>`, so exactly one run carries that
step name. This looks for it among the dispatch runs created since `--started`.

Prints the run id and creation time as `<id> <created_at>` and exits 0 when the
run is found, exits 1 when it never appears before the deadline, and exits 2
when more than one run carries the id (it never picks one of them). A failed
GitHub read is retried until the deadline, never taken as "no run".
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time

JOB_PREFIX = "dispatch-correlation "


class AmbiguousBinding(Exception):
    """More than one run carries the same correlation id."""


def bind(runs, job_names, nonce):
    """Return the run (dict with ``id``) whose job steps name ``nonce``, or None.

    ``runs``: candidate runs, each with ``id``. ``job_names(run_id)``: the step
    names of that run's jobs. Only an exact `dispatch-correlation <nonce>` matches, so
    a concurrent dispatch with another id is never picked. Two runs carrying the
    same id raise AmbiguousBinding rather than picking either.
    """
    wanted = JOB_PREFIX + nonce
    matches = [run for run in runs if wanted in job_names(run["id"])]
    if len(matches) > 1:
        raise AmbiguousBinding(f"runs {', '.join(str(run['id']) for run in matches)} all carry {wanted!r}")
    return matches[0] if matches else None


READ_TIMEOUT = 60


def _gh(*args: str) -> str:
    # Each read is bounded, so one stalled call cannot use up the deadline.
    return subprocess.run(["gh", *args], check=True, capture_output=True, text=True,
                          encoding="utf-8", timeout=READ_TIMEOUT).stdout


def main(argv=None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", required=True)
    parser.add_argument("--nonce", required=True)
    parser.add_argument("--started", required=True, help="UTC timestamp before the dispatch")
    parser.add_argument("--timeout", type=int, default=600)
    parser.add_argument("--interval", type=int, default=15)
    args = parser.parse_args(argv)

    def candidates():
        out = _gh("run", "list", "--repo", args.repo, "--workflow", "build.yml",
                  "--event", "workflow_dispatch", "--branch", "main", "--limit", "50",
                  "--json", "databaseId,createdAt")
        return [{"id": item["databaseId"], "created_at": item["createdAt"]}
                for item in json.loads(out) if item["createdAt"] >= args.started]

    def job_names(run_id):
        out = _gh("api", f"repos/{args.repo}/actions/runs/{run_id}/jobs?per_page=100",
                  "--jq", "[.jobs[].steps[]?.name]")
        return json.loads(out)

    return poll(candidates, job_names, args.nonce, args.timeout, args.interval)


def poll(candidates, job_names, nonce, timeout, interval, clock=time.monotonic, sleep=time.sleep) -> int:
    """Bind ``nonce`` until ``timeout`` seconds pass; a failed read is retried."""
    deadline = clock() + timeout
    while True:
        try:
            run = bind(candidates(), job_names, nonce)
        except AmbiguousBinding as error:
            print(f"bind_dispatch_run: {error}; refusing to pick one", file=sys.stderr)
            return 2
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired, json.JSONDecodeError) as error:
            print(f"bind_dispatch_run: read failed, retrying: {error}", file=sys.stderr)
            run = None
        if run:
            print(run["id"], run["created_at"])
            return 0
        if clock() >= deadline:
            return 1
        sleep(interval)


if __name__ == "__main__":
    sys.exit(main())
