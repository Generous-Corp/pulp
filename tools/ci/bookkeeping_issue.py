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
# Trackers the workflows opened before this script took over. They carry no
# `pulp-bookkeeping` marker and not always the `ci` label, so they are found by
# the legacy marker anywhere in the body or by the exact legacy title, and then
# adopted instead of duplicated.
LEGACY = {
    "coverage-upload-watchdog": {
        "markers": ["<!-- coverage-upload-watchdog -->"],
        "titles": ["Coverage uploads stalled \u2014 main has no recent successful Coverage run"],
    },
    "runner-topology-check": {
        "markers": [],
        "titles": ["Runner topology: a routing lane points at labels nothing serves"],
    },
}
# The old topology workflow wrote its tracker with RELEASE_BOT_TOKEN, a personal
# access token, so its author is a person rather than github-actions[bot]. That
# person is a repository member; strangers are not.
TRUSTED_AUTHORS = {"github-actions[bot]"}
TRUSTED_ASSOCIATIONS = {"OWNER", "MEMBER", "COLLABORATOR"}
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


def is_tracker(workflow: str, issue: dict[str, Any]) -> bool:
    if "pull_request" in issue:
        return False
    if ((issue.get("user") or {}).get("login") not in TRUSTED_AUTHORS
            and issue.get("author_association") not in TRUSTED_ASSOCIATIONS):
        return False
    text = issue.get("body") or ""
    if text.split("\n", 1)[0] == marker(workflow):
        return True
    legacy = LEGACY.get(workflow, {})
    return (any(m in text for m in legacy.get("markers", []))
            or issue.get("title") in legacy.get("titles", []))


def label_names(issue: dict[str, Any]) -> list[str]:
    names = [item.get("name", "") if isinstance(item, dict) else str(item)
             for item in issue.get("labels") or []]
    return [name for name in names if name]


def reconcile(workflow: str, state: str, error_line: str, run_url: str,
              repo: str, api: Api = gh_api) -> str:
    config = OWNERS[workflow]
    # Recovery only needs the open trackers; a failure also looks at closed ones
    # so the same tracker is reopened rather than duplicated.
    pages = api(["-X", "GET", "--paginate", "--slurp", f"/repos/{repo}/issues",
                 "-f", f"state={'open' if state == 'ok' else 'all'}", "-f", "per_page=100"], None)
    if not isinstance(pages, list) or not pages or any(not isinstance(page, list) for page in pages):
        raise RuntimeError("Expected pages of repository issues")
    tracked = sorted((issue for page in pages for issue in page if is_tracker(workflow, issue)),
                     key=lambda item: item["number"])
    # Closed trackers are history: the old workflows opened a fresh issue after
    # each recovery. The oldest open tracker is canonical; with none open the
    # newest closed one is reopened.
    open_trackers = [item for item in tracked if item.get("state") == "open"]
    issue = open_trackers[0] if open_trackers else (tracked[-1] if tracked else None)
    if state == "ok":
        for item in open_trackers:
            api(["-X", "PATCH", f"/repos/{repo}/issues/{item['number']}",
                 "-f", "state=closed", "-f", "state_reason=completed"], None)
        return "closed " + ", ".join(f"#{item['number']}" for item in open_trackers) if open_trackers else "none"
    payload = {"title": config["title"], "body": body(workflow, error_line, run_url),
               "labels": ["ci", *config.get("labels", [])]}
    if issue:
        labels = sorted({*label_names(issue), *payload["labels"]})
        api(["-X", "PATCH", f"/repos/{repo}/issues/{issue['number']}", "--input", "-"],
            json.dumps({**payload, "labels": labels, "state": "open"}))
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
