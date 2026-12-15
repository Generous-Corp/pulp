#!/usr/bin/env python3
"""Maintain one owner-routed issue for each scheduled bookkeeping workflow."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
from pathlib import Path
from typing import Any, Callable

HERE = Path(__file__).resolve().parent
OWNERS = json.loads((HERE / "bookkeeping_owners.json").read_text(encoding="utf-8"))
MARKER_PREFIX = "<!-- pulp-bookkeeping:"
MAX_ERROR = 2000
Api = Callable[[list[str], str | None], Any]


def gh_api(args: list[str], stdin: str | None = None) -> Any:
    result = subprocess.run(["gh", "api", *args], input=stdin, capture_output=True,
                            text=True, encoding="utf-8", check=False, timeout=60)
    if result.returncode:
        raise RuntimeError(result.stderr.strip()[:300])
    return json.loads(result.stdout) if result.stdout.strip() else None


def marker(workflow: str) -> str:
    return f"{MARKER_PREFIX}{workflow} -->"


def body(workflow: str, error_line: str, run_url: str) -> str:
    config = OWNERS[workflow]
    return (f"{marker(workflow)}\nThe `{workflow}` bookkeeping workflow failed on main.\n\n"
            f"Declared owner: `{config['owner']}`\n\nFirst error annotation:\n```\n"
            f"{error_line[:MAX_ERROR]}\n```\n\nRun: {run_url}\n\n"
            "A later green run closes this issue.")


def reconcile(workflow: str, state: str, error_line: str, run_url: str,
              repo: str, api: Api = gh_api) -> str:
    config = OWNERS[workflow]
    pages = api(["-X", "GET", "--paginate", "--slurp", f"/repos/{repo}/issues",
                 "-f", "state=all", "-f", "labels=ci",
                 "-f", "per_page=100"], None)
    if not isinstance(pages, list) or not pages or any(not isinstance(page, list) for page in pages):
        raise RuntimeError("Expected pages of repository issues")
    tracked = [
        issue for page in pages for issue in page
        if "pull_request" not in issue
        and (issue.get("user") or {}).get("login") == "github-actions[bot]"
        and (issue.get("body") or "").split("\n", 1)[0] == marker(workflow)
    ]
    if len(tracked) > 1:
        raise RuntimeError(f"Multiple tracking issues for {workflow}")
    issue = tracked[0] if tracked else None
    if state == "ok":
        if issue and issue.get("state") == "open":
            api(["-X", "PATCH", f"/repos/{repo}/issues/{issue['number']}",
                 "-f", "state=closed", "-f", "state_reason=completed"], None)
            return f"closed #{issue['number']}"
        return "none"
    payload = {"title": config["title"], "body": body(workflow, error_line, run_url),
               "labels": ["ci"]}
    if issue:
        api(["-X", "PATCH", f"/repos/{repo}/issues/{issue['number']}", "--input", "-"],
            json.dumps({**payload, "state": "open"}))
        return f"updated #{issue['number']}"
    api(["-X", "POST", f"/repos/{repo}/issues", "--input", "-"], json.dumps(payload))
    return "opened"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workflow", choices=sorted(OWNERS))
    parser.add_argument("--state", choices=("failed", "ok"), required=True)
    parser.add_argument("--error-file", type=Path)
    parser.add_argument("--run-url", default=os.environ.get("GITHUB_RUN_URL", ""))
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""))
    args = parser.parse_args()
    error_line = "(no ::error:: annotation captured)"
    if args.error_file and args.error_file.is_file():
        error_line = args.error_file.read_text(encoding="utf-8", errors="replace").strip() or error_line
    print(reconcile(args.workflow, args.state, error_line, args.run_url, args.repo))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
