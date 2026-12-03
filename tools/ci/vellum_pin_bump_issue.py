#!/usr/bin/env python3
"""Keep one tracking issue for a failing Vellum pin bump.

``--state failed`` opens (or comments on) the single open issue titled
"Vellum pin bump failed" with the updater's refusal; with ``--no-repeat`` it
opens the issue but leaves an open one alone, which the push-triggered runs
use so one standing refusal is not posted on every merge. ``--state ok`` closes
it with a comment. The scheduled workflow calls this so a refusal, such as a
renderer-lock change or a digest mismatch, is a visible issue and not only a red run.
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

TITLE = "Vellum pin bump failed"
MAX_LOG = 3000
# Who the workflow's github.token posts as; gh prints the App login with either spelling.
BOT_AUTHORS = ("github-actions[bot]", "app/github-actions", "github-actions")


def run(*args: str) -> str:
    result = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", check=False)
    if result.returncode != 0:
        raise RuntimeError(f"{' '.join(args[:3])} failed: {result.stderr.strip()}")
    return result.stdout


def find_open(repo: str) -> int | None:
    issues = json.loads(run("gh", "issue", "list", "--repo", repo, "--state", "open", "--search",
                            f'"{TITLE}" in:title', "--json", "number,title,author", "--limit", "20") or "[]")
    numbers = [i["number"] for i in issues if i["title"] == TITLE and (i.get("author") or {}).get("login") in BOT_AUTHORS]
    return min(numbers) if numbers else None


def comment_text(log: str, run_url: str) -> str:
    return (f"The pin bump was refused or failed ({run_url}).\n\n```\n"
            f"{log.strip()[-MAX_LOG:]}\n```\n\nNo pull request was opened. A refusal about the "
            "renderer lock means Vellum's renderer pin moved: advance Pulp's Skia pin first "
            "(render-toolchain-update skill). This issue closes itself when a later run succeeds.")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--state", choices=("failed", "ok"), required=True)
    parser.add_argument("--log", type=Path)
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""))
    parser.add_argument("--run-url", default="")
    parser.add_argument("--no-repeat", action="store_true",
                        help="open the issue if none is open, but do not comment on an open one")
    args = parser.parse_args(argv)
    existing = find_open(args.repo)
    if args.state == "ok":
        if existing is not None:
            run("gh", "issue", "close", str(existing), "--repo", args.repo,
                "--comment", f"A later run succeeded ({args.run_url}).")
            print(f"closed #{existing}")
        return 0
    log = args.log.read_text(encoding="utf-8", errors="replace") if args.log and args.log.is_file() else "(no log)"
    text = comment_text(log, args.run_url)
    if existing is None:
        run("gh", "issue", "create", "--repo", args.repo, "--title", TITLE, "--body", text)
        print("opened the tracking issue")
    elif args.no_repeat:
        print(f"#{existing} is already open; not repeating the refusal")
    else:
        run("gh", "issue", "comment", str(existing), "--repo", args.repo, "--body", text)
        print(f"commented on #{existing}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
