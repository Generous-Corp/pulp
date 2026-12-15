#!/usr/bin/env python3
"""Open the A2T scope-history re-pin PR before the 75% guard turns the gate red.

`gpu-trace-overhead-acceptance-selftest` fails every PR head and merge group
once the scope-touching history window passes 75% of `A2T_SCOPE_HISTORY_LIMIT`,
until `A2T_SCOPE_HISTORY_BASE` is re-pinned (decisions contract row 22). The
re-pin is a one-line change a person made each time, usually after the gate was
already red. This makes the same change early and mechanically:

- below 60% of the limit: nothing;
- from 60%: pick the first-parent scope-touching commit that leaves 25% of the
  window, rewrite only `A2T_SCOPE_HISTORY_BASE`, and open ONE PR through
  `shipyard pr --base main --no-arm` (normal review; never armed or merged here);
- while a re-pin PR is already open: open nothing, and at 70% or more comment
  once on that PR so a stalled re-pin is seen before the guard fires.

The guard is untouched: the limit, the 75% ratio and `A2T_SCOPE_BASE` never move.
The PR is found by its branch prefix, and only when its head lives in the target
repository and its base is main, so a fork cannot suppress the real re-pin. An
alert is deduplicated only by a marker comment written by the automation login.

    a2t_repin.py --repo-path <full-history checkout> --repo owner/name [--open-pr] [--workdir DIR]

Without `--open-pr` it only reports the plan: it opens no PR and posts no comment.
Opening a PR and alerting both need `--open-pr`; nothing schedules this tool, so an
operator or a job invokes it (the push-to-main job only reconciles the issue). Run it where `shipyard` and `ghapp`
or `gh` credentials exist and the checkout has full first-parent history (a
shallow or blob:none clone can miscount).
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import Callable

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import a2t_headroom_annotation as ann  # noqa: E402

BRANCH_PREFIX = "chore/a2t-history-repin"
PIN_FILE = "tools/scripts/gpu_trace_overhead_acceptance.py"
EARLY_RATIO = ann.EARLY_WARNING_RATIO  # 0.60: open the PR
ALERT_RATIO = 0.70                     # a still-open PR becomes an alert
KEEP_RATIO = 0.25                      # share of the window a re-pin retains
ALERT_MARKER = "<!-- a2t-repin-alert -->"
AUTOMATION_LOGINS = ("shipyard-local[bot]", "github-actions[bot]")
PAGE_SIZE = 100
MAX_PAGES = 10
PIN_RE = re.compile(r'^(A2T_SCOPE_HISTORY_BASE = ")([0-9a-f]{40})(")$', re.MULTILINE)

GhApi = Callable[[list[str], "str | None"], object]


def plan(revisions: list[str], limit: int) -> str | None:
    """The new base: the revision that leaves KEEP_RATIO of the window after it.

    `revisions` are the scope-touching first-parent revisions between the
    current pin and source, oldest first, exactly as the guard counts them. The
    guard walks `base..source`, so choosing revisions[n - keep - 1] as the base
    leaves the last `keep` of them in the window.
    """
    keep = int(limit * KEEP_RATIO)
    index = len(revisions) - keep - 1
    return revisions[index] if index >= 0 else None


def rewrite(text: str, new_base: str) -> str:
    """Replace only the A2T_SCOPE_HISTORY_BASE value."""
    if len(PIN_RE.findall(text)) != 1:
        raise ValueError("expected exactly one A2T_SCOPE_HISTORY_BASE assignment")
    return PIN_RE.sub(lambda m: f"{m.group(1)}{new_base}{m.group(3)}", text)


def level(count: int, limit: int) -> str:
    if count >= ALERT_RATIO * limit:
        return "alert"
    if count >= EARLY_RATIO * limit:
        return "early"
    return "ok"


def paged(api: GhApi, url: str, *params: str) -> list[dict]:
    """Every item of a list endpoint, up to MAX_PAGES pages."""
    items: list[dict] = []
    for page in range(1, MAX_PAGES + 1):
        batch = api(["--method", "GET", url, *params, "-f", f"per_page={PAGE_SIZE}",
                     "-f", f"page={page}"], None) or []
        items.extend(batch)
        if len(batch) < PAGE_SIZE:
            break
    return items


def open_repin_prs(repo: str, api: GhApi) -> list[dict]:
    """Open re-pin PRs: prefix branch, head in `repo` itself, base main."""
    prs = paged(api, f"/repos/{repo}/pulls", "-f", "state=open")
    return [p for p in prs
            if str((p.get("head") or {}).get("ref", "")).startswith(BRANCH_PREFIX)
            and ((p.get("head") or {}).get("repo") or {}).get("full_name") == repo
            and (p.get("base") or {}).get("ref") == "main"]


def alert_text(pr: dict, count: int, limit: int) -> str:
    budget = int(limit * 0.75)
    return (f"{ALERT_MARKER}\nThe A2T scope-history window is at {count} of {limit} "
            f"({count / limit:.0%}) and this re-pin is still open. The required gate fails every "
            f"PR and merge group once the count passes {budget}. Review and land this PR; "
            "do not raise A2T_SCOPE_HISTORY_LIMIT (decisions contract row 22).")


def reconcile(count: int, limit: int, revisions: Callable[[], list[str]], repo: str,
              api: GhApi, open_pr: Callable[[str, int, int], str], *,
              write: bool = False,
              automation_logins: tuple[str, ...] = AUTOMATION_LOGINS) -> str:
    """Decide and act; returns 'none', 'pr-open #N', 'alert #N', 'planned <sha>' or 'opened <ref>'."""
    state = level(count, limit)
    if state == "ok":
        return "none"
    existing = open_repin_prs(repo, api)
    if existing:
        number = existing[0]["number"]
        if state != "alert":
            return f"pr-open #{number}"
        comments = paged(api, f"/repos/{repo}/issues/{number}/comments")
        if any(ALERT_MARKER in (c.get("body") or "")
               and ((c.get("user") or {}).get("login")) in automation_logins
               for c in comments):
            return f"pr-open #{number}"
        if not write:
            return f"alert #{number} (dry run, nothing posted)"
        api(["-X", "POST", f"/repos/{repo}/issues/{number}/comments", "--input", "-"],
            json.dumps({"body": alert_text(existing[0], count, limit)}))
        print(f"::warning title={ann.TITLE}::re-pin PR #{number} is still open at "
              f"{count}/{limit} ({count / limit:.0%})")
        return f"alert #{number}"
    new_base = plan(revisions(), limit)
    if new_base is None:
        return "none"
    return open_pr(new_base, count, limit)


def gh_api(args: list[str], stdin: str | None = None) -> object:
    return ann.gh_api(args, stdin)


def git(path: Path, *args: str) -> str:
    done = subprocess.run(["git", *args], cwd=path, capture_output=True, text=True, encoding="utf-8", timeout=600)
    if done.returncode != 0:
        raise RuntimeError(f"git {' '.join(args[:2])} failed: {done.stderr.strip()[:300]}")
    return done.stdout.strip()


def make_pr_opener(repo_path: Path, workdir: Path, dry_run: bool) -> Callable[[str, int, int], str]:
    def open_pr(new_base: str, count: int, limit: int) -> str:
        if dry_run:
            return f"planned {new_base}"
        branch = f"{BRANCH_PREFIX}-{new_base[:10]}"
        git(repo_path, "worktree", "add", "-b", branch, str(workdir), "origin/main")
        pin = workdir / PIN_FILE
        pin.write_text(rewrite(pin.read_text(encoding="utf-8"), new_base), encoding="utf-8")
        title = "chore: re-pin A2T scope-history base to restore headroom"
        message = (f"{title}\n\nThe scope-touching history window holds {count} of {limit} "
                   f"revisions ({count / limit:.0%}); the gate fails past 75%. Move only "
                   f"A2T_SCOPE_HISTORY_BASE to a protected-main first-parent commit that "
                   f"leaves {int(limit * KEEP_RATIO)} revisions.\n\n"
                   "Opened by tools/ci/a2t_repin.py.\n")
        git(workdir, "add", PIN_FILE)
        git(workdir, "commit", "-q", "-m", message)
        subprocess.run(["shipyard", "pr", "--base", "main", "--no-arm", "--title", title],
                       cwd=workdir, check=True, timeout=1800)
        return f"opened {branch}"
    return open_pr


def measure(repo_path: Path) -> tuple[int, int, Callable[[], list[str]]]:
    """Count the window with the counting code that ships next to this helper.

    `repo_path` supplies Git data only. Importing from it would run whatever a
    checked-out branch contains under this tool's credentials, and would take the
    limit from that branch instead of the trusted source.
    """
    sys.path.insert(0, str(HERE.parent / "scripts"))
    import gpu_trace_overhead_acceptance as a2t
    source = git(repo_path, "rev-parse", "origin/main")
    manifest = a2t._load_a2t_scope_manifest(repo_path, source)
    revisions = a2t._a2t_scope_touching_revision_ids(repo_path, source, manifest["scope_paths"])
    return len(revisions), a2t.A2T_SCOPE_HISTORY_LIMIT, lambda: revisions


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--repo-path", type=Path, required=True)
    ap.add_argument("--repo", required=True)
    ap.add_argument("--open-pr", action="store_true")
    ap.add_argument("--workdir", type=Path)
    args = ap.parse_args(argv[1:])
    if args.open_pr and not args.workdir:
        ap.error("--open-pr needs --workdir (a new worktree path under the host worktree root)")
    count, limit, revisions = measure(args.repo_path)
    opener = make_pr_opener(args.repo_path, args.workdir or Path("."), not args.open_pr)
    print(f"a2t repin: {count}/{limit} -> {reconcile(count, limit, revisions, args.repo, gh_api, opener, write=args.open_pr)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
