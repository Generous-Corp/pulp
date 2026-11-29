#!/usr/bin/env python3
"""Open the one pull request that moves pulp.lock to a verified Vellum release.

Run by .github/workflows/vellum-pin-bump.yml after tools/deps/pulp_lock_update.py
has rewritten the working tree. It never rewrites history and never merges:

* one branch per tag, ``bot/vellum-pin-<tag>``, created once;
* a pull request that is already open for that tag is left alone;
* a pull request for that tag that was closed or merged is not reopened, so
  closing a bump PR means "skip this release";
* any other open bump PR is superseded: it is closed with a comment once the
  new one exists, so at most one bump PR is open.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import re
import subprocess
import sys
from pathlib import Path

BRANCH_PREFIX = "bot/vellum-pin-"
TAG = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+$")
FILES = ["pulp.lock", "tools/deps/manifest.json", "DEPENDENCIES.md", "NOTICE.md"]
TRAILERS = (
    'Skill-Update: skip skill=packages reason="Vellum pin bump; manifest.json changes only the Vellum pin fields"\n'
    'Skill-Update: skip skill=render-toolchain-update reason="Vellum pin bump verified by pulp_lock_update.py and the strict audit"'
)


def branch_for(tag: str) -> str:
    if not TAG.fullmatch(tag):
        raise ValueError(f"{tag!r} is not a release tag")
    return BRANCH_PREFIX + tag


def plan(tag: str, open_prs: list[dict], prs_for_branch: list[dict], branch_exists: bool = False) -> dict:
    """What to do: skip (already open or deliberately closed) or create, closing superseded PRs.

    A branch that exists with no pull request is a half-finished earlier run (the
    push landed, opening the PR failed): the PR is opened from it rather than the
    branch being created again.
    """
    branch = branch_for(tag)
    if any(pr["headRefName"] == branch for pr in open_prs):
        return {"action": "skip-open", "supersede": [], "push": False}
    if prs_for_branch:
        return {"action": "skip-decided", "supersede": [], "push": False}
    superseded = [pr["number"] for pr in open_prs
                  if pr["headRefName"].startswith(BRANCH_PREFIX) and not pr.get("isCrossRepository")]
    return {"action": "create", "supersede": superseded, "push": not branch_exists}


def body(tag: str, lock: dict) -> str:
    v = lock["vellum"]
    return (
        f"Moves the Vellum pin to {tag}.\n\n"
        f"- commit `{v['sha']}`\n"
        f"- sdk `{v['sdk_url']}`\n"
        f"- sdk_digest `{v['sdk_digest']}`\n"
        f"- gpu_runtime_digest `{v['gpu_runtime_digest']}`\n"
        f"- renderer lock digest `{lock['render_toolchain']['lock_digest']}`\n\n"
        "The release's published SHA256SUMS was required and both archives were "
        "downloaded and hashed against it (`tools/deps/pulp_lock_update.py`); the "
        "strict dependency audit agrees with the new pin. Nothing else changed.\n\n"
        "`chore(deps)` is not a `fix` or `feat`, so this does not release Pulp by itself; "
        "the new pin ships with the next release.\n\n"
        "Close this PR to skip this release; the next Vellum release opens a new one.\n"
    )


def run(*args: str, check: bool = True) -> str:
    result = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", check=False)
    if check and result.returncode != 0:
        raise RuntimeError(f"{' '.join(args[:3])} failed: {result.stderr.strip()}")
    return result.stdout if result.returncode == 0 else ""


def succeeds(*args: str) -> bool:
    return subprocess.run(args, capture_output=True, check=False).returncode == 0


def gh_json(*args: str) -> list[dict]:
    return json.loads(run("gh", *args) or "[]")


def open_pull_requests(repo: str) -> list[dict]:
    """Every open PR, all pages (a bare `gh pr list` stops at its --limit)."""
    out = run("gh", "api", "--paginate", f"repos/{repo}/pulls?state=open&per_page=100", "--jq",
              '.[] | {number, headRefName: .head.ref, '
              'isCrossRepository: (.head.repo.full_name != .base.repo.full_name)}')
    return [json.loads(line) for line in out.splitlines() if line.strip()]


def bot_identity() -> tuple[str, str]:
    """The login and noreply address of the account GH_TOKEN belongs to."""
    out = run("gh", "api", "user", "--jq", '.login + " " + (.id | tostring)').split()
    if len(out) != 2 or not out[1].isdigit():
        raise RuntimeError("cannot resolve the account behind GH_TOKEN")
    login, user_id = out
    return login, f"{user_id}+{login}@users.noreply.github.com"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--tag", required=True)
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", ""))
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)
    branch = branch_for(args.tag)
    open_prs = open_pull_requests(args.repo)
    for_branch = gh_json("pr", "list", "--repo", args.repo, "--state", "all", "--head", branch,
                         "--json", "number,state")
    exists = succeeds("gh", "api", f"repos/{args.repo}/git/ref/heads/{branch}")
    decision = plan(args.tag, open_prs, for_branch, exists)
    print(f"vellum pin bump {args.tag}: {decision['action']}" + (" (branch exists)" if exists else ""))
    if decision["action"] != "create" or args.dry_run:
        return 0
    title = f"chore(deps): pin Vellum {args.tag}"
    if decision["push"]:
        lock = json.loads(Path("pulp.lock").read_text(encoding="utf-8"))
        if lock["vellum"]["tag"] != args.tag:
            print(f"working tree pins {lock['vellum']['tag']}, not {args.tag}; run the updater first", file=sys.stderr)
            return 1
        name, email = bot_identity()
        run("git", "switch", "-c", branch)
        run("git", "add", "--", *FILES)
        run("git", "-c", f"user.name={name}", "-c", f"user.email={email}",
            "commit", "-m", f"{title}\n\n{TRAILERS}\n")
        header = "AUTHORIZATION: basic " + base64.b64encode(
            f"x-access-token:{os.environ['GH_TOKEN']}".encode()).decode()
        run("git", "-c", f"http.https://github.com/.extraheader={header}",
            "push", f"https://github.com/{args.repo}.git", f"{branch}:{branch}")
    else:
        # Reuse the earlier push only if it really pins this tag.
        raw = run("gh", "api", "-H", "Accept: application/vnd.github.raw",
                  f"repos/{args.repo}/contents/pulp.lock?ref={branch}")
        lock = json.loads(raw or "{}")
        if lock.get("vellum", {}).get("tag") != args.tag:
            print(f"{branch} exists but does not pin {args.tag}; leaving it for a human", file=sys.stderr)
            return 1
    created = run("gh", "pr", "create", "--repo", args.repo, "--base", "main", "--head", branch,
                  "--title", title, "--body", body(args.tag, lock)).strip()
    for number in decision["supersede"]:
        run("gh", "pr", "close", str(number), "--repo", args.repo,
            "--comment", f"Superseded by the Vellum {args.tag} pin bump: {created or branch}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
