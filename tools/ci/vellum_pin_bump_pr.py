#!/usr/bin/env python3
"""Open the one pull request that moves pulp.lock to a verified Vellum release.

Run by .github/workflows/vellum-pin-bump.yml after tools/deps/pulp_lock_update.py
has rewritten the working tree. It never rewrites history and never merges:

* one branch per tag, ``bot/vellum-pin-<tag>``, created once;
* a pull request that is already open for that tag is left alone (only a pull
  request from this repository and authored by the bot's own account counts: a
  fork PR with the same branch name must not suppress a bump);
* a branch that already exists is adopted only if it is exactly one commit that
  changes only the four bump files, with the same contents the updater just
  verified; anything else is left for a human;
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


def tag_key(branch: str) -> tuple[int, ...] | None:
    tag = branch[len(BRANCH_PREFIX):] if branch.startswith(BRANCH_PREFIX) else ""
    return tuple(int(n) for n in tag[1:].split(".")) if TAG.fullmatch(tag) else None


def older_bump_prs(tag: str, open_prs: list[dict], bot: str) -> list[int]:
    """Open bot bump PRs for a strictly older tag: the only ones a newer bump replaces."""
    new = tag_key(BRANCH_PREFIX + tag)
    return [pr["number"] for pr in open_prs
            if counts(pr, bot) and (old := tag_key(pr["headRefName"])) is not None and old < new]


def counts(pr: dict, bot: str) -> bool:
    """A PR counts only if it comes from this repository and the bot opened it."""
    return not pr.get("isCrossRepository") and pr.get("author") == bot


def plan(tag: str, open_prs: list[dict], prs_for_branch: list[dict], branch_exists: bool = False,
         *, bot: str) -> dict:
    """What to do: skip (already open or deliberately closed) or create, closing superseded PRs.

    A branch that exists with no pull request is a half-finished earlier run (the
    push landed, opening the PR failed): the PR is opened from it only after
    ``branch_matches`` has shown it holds exactly the verified change.
    """
    branch = branch_for(tag)
    new = tag_key(branch)
    if any(counts(pr, bot) and (other := tag_key(pr["headRefName"])) is not None and other > new
           for pr in open_prs):
        # A newer bump is already open; an older dispatch must not open beside it.
        return {"action": "skip-newer", "supersede": [], "push": False}
    if any(pr["headRefName"] == branch and counts(pr, bot) for pr in open_prs):
        # Retry closing older bump PRs a failed earlier run left open.
        return {"action": "skip-open", "supersede": older_bump_prs(tag, open_prs, bot), "push": False}
    if any(counts(pr, bot) for pr in prs_for_branch):
        return {"action": "skip-decided", "supersede": [], "push": False}
    return {"action": "create", "supersede": older_bump_prs(tag, open_prs, bot), "push": not branch_exists}


def body(tag: str, lock: dict) -> str:
    v = lock["vellum"]
    sdk_pins = "".join(
        f"- {platform} SDK `{sdk['url']}` (digest `{sdk['digest']}`, "
        f"staging manifest `{sdk['manifest_digest']}`)\n"
        for platform, sdk in sorted(v["sdk"].items())
    )
    gpu_pins = "".join(
        f"- {platform} gpu-runtime digest `{gpu['digest']}`\n"
        for platform, gpu in sorted(v["gpu_runtime"].items())
    )
    return (
        f"Moves the Vellum pin to {tag}.\n\n"
        f"- commit `{v['sha']}`\n"
        f"{sdk_pins}{gpu_pins}"
        f"- renderer lock digest `{lock['render_toolchain']['lock_digest']}`\n\n"
        "The pinned archives were downloaded and hashed, and the hashes match the checksums "
        "published in the same release (`SHA256SUMS` and, for a gpu-runtime archive, its own "
        "checksum file; all that list it must agree; `tools/deps/pulp_lock_update.py`); the strict "
        "dependency audit agrees with the new pin. The release must also be marked immutable, "
        "and GitHub's per-asset `sha256:` digests must agree with those checksums. All of "
        "these come from the same origin as the archives, so they show integrity, not "
        "authorship: no attestation or signature is checked, so review the release itself "
        "before approving.\n\n"
        "`chore(deps)` is not a `fix` or `feat`, so this does not release Pulp by itself; "
        "the new pin ships with the next release.\n\n"
        "Close this PR to skip this release; the next Vellum release opens a new one.\n"
    )


def run(*args: str, check: bool = True, env: dict[str, str] | None = None) -> str:
    """Run a command. Secrets travel in ``env``, never argv, and never reach an error."""
    result = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", check=False,
                            env={**os.environ, **env} if env else None)
    if check and result.returncode != 0:
        stderr = result.stderr.strip()
        for secret in [*(env or {}).values(), os.environ.get("GH_TOKEN", "")]:
            if secret:
                stderr = stderr.replace(secret, "***")
        raise RuntimeError(f"{' '.join(args[:2])} failed: {stderr}")
    return result.stdout if result.returncode == 0 else ""


def succeeds(*args: str) -> bool:
    return subprocess.run(args, capture_output=True, check=False).returncode == 0


PR_FIELDS = ('{number, state, headRefName: .head.ref, author: .user.login, '
             'isCrossRepository: (.head.repo.full_name != .base.repo.full_name)}')


def pull_requests_for_branch(repo: str, branch: str) -> list[dict]:
    """Every PR, open or not, whose head is this branch of this repository."""
    owner = repo.split("/")[0]
    out = run("gh", "api", "--paginate", f"repos/{repo}/pulls?state=all&head={owner}:{branch}&per_page=100",
              "--jq", ".[] | " + PR_FIELDS)
    return [json.loads(line) for line in out.splitlines() if line.strip()]


def branch_matches(repo: str, branch: str) -> str:
    """The branch's head sha if it is one commit on main touching only FILES with the working-tree bytes, else ""."""
    cmp = json.loads(run("gh", "api", f"repos/{repo}/compare/main...{branch}") or "{}")
    names = [f.get("filename") for f in cmp.get("files", [])]
    commits = cmp.get("commits") or []
    if cmp.get("ahead_by") != 1 or len(commits) != 1 or not commits[0].get("sha") or not names or len(names) > len(FILES) or not set(names) <= set(FILES):
        return ""
    for path in FILES:
        remote = run("gh", "api", "-H", "Accept: application/vnd.github.raw",
                     f"repos/{repo}/contents/{path}?ref={commits[0]['sha']}", check=False)
        if remote != Path(path).read_text(encoding="utf-8"):
            return ""
    return commits[0]["sha"]


def open_pull_requests(repo: str) -> list[dict]:
    """Every open PR, all pages (a bare `gh pr list` stops at its --limit)."""
    out = run("gh", "api", "--paginate", f"repos/{repo}/pulls?state=open&per_page=100", "--jq",
              ".[] | " + PR_FIELDS)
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
    name, email = bot_identity()
    open_prs = open_pull_requests(args.repo)
    for_branch = pull_requests_for_branch(args.repo, branch)
    exists = succeeds("gh", "api", f"repos/{args.repo}/git/ref/heads/{branch}")
    decision = plan(args.tag, open_prs, for_branch, exists, bot=name)
    print(f"vellum pin bump {args.tag}: {decision['action']}" + (" (branch exists)" if exists else ""))
    if decision["action"] == "skip-open" and decision["supersede"] and not args.dry_run:
        mine = next(pr for pr in open_prs if pr["headRefName"] == branch and counts(pr, name))
        for number in decision["supersede"]:
            run("gh", "pr", "close", str(number), "--repo", args.repo,
                "--comment", f"Superseded by the Vellum {args.tag} pin bump: #{mine['number']}")
    if decision["action"] != "create" or args.dry_run:
        return 0
    title = f"chore(deps): pin Vellum {args.tag}"
    lock = json.loads(Path("pulp.lock").read_text(encoding="utf-8"))
    if lock["vellum"]["tag"] != args.tag:
        print(f"working tree pins {lock['vellum']['tag']}, not {args.tag}; run the updater first", file=sys.stderr)
        return 1
    expected = ""
    if decision["push"]:
        run("git", "switch", "-c", branch)
        run("git", "add", "--", *FILES)
        run("git", "-c", f"user.name={name}", "-c", f"user.email={email}",
            "commit", "-m", f"{title}\n\n{TRAILERS}\n")
        header = "AUTHORIZATION: basic " + base64.b64encode(
            f"x-access-token:{os.environ['GH_TOKEN']}".encode()).decode()
        run("git", "push", f"https://github.com/{args.repo}.git", f"{branch}:{branch}",
            env={"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "http.https://github.com/.extraheader",
                 "GIT_CONFIG_VALUE_0": header})
        expected = run("git", "rev-parse", "HEAD").strip()
    else:
        expected = branch_matches(args.repo, branch)
        if not expected:
            print(f"{branch} exists but is not exactly the verified bump commit; leaving it for a human",
                  file=sys.stderr)
            return 1
    created = run("gh", "pr", "create", "--repo", args.repo, "--base", "main", "--head", branch,
                  "--title", title, "--body", body(args.tag, lock)).strip()
    opened = created.rstrip("/").rsplit("/", 1)[-1]
    actual = run("gh", "api", f"repos/{args.repo}/pulls/{opened}", "--jq", ".head.sha").strip()
    if not opened.isdigit() or actual != expected:
        # The branch moved after it was verified: the PR must not stand on the verification claim.
        if opened.isdigit():
            run("gh", "pr", "close", opened, "--repo", args.repo,
                "--comment", f"Closed: the branch head {actual or '?'} is not the verified commit {expected}.")
        print(f"{branch} moved after verification; closed {created}", file=sys.stderr)
        return 1
    for number in decision["supersede"]:
        run("gh", "pr", "close", str(number), "--repo", args.repo,
            "--comment", f"Superseded by the Vellum {args.tag} pin bump: {created}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
