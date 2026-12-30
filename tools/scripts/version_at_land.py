#!/usr/bin/env python3
"""version_at_land.py — single-writer version assignment on main (T1.1).

The problem: every `fix:`/`feat:` PR must hand-write a version number ABOVE
main's current value into `CMakeLists.txt` / `.claude-plugin/*.json`. That is a
shared counter — only one PR can own `main+1` — so N parallel PRs endlessly
re-bump and re-conflict on the VERSION line (the biggest single source of
merge-land thrash; see planning/2026-07-07-parallel-merge-land-coordination.md).

The fix: PRs stop hand-bumping. This bot — the single writer, running post-merge
on `main` — assigns the explicit semver once, in commit order, when it is the
sole writer. No two PRs ever contend for the same number.

To assign the RIGHT number the bot must reproduce exactly what the hand-bump
model wrote. That model does NOT read positive `Version-Bump:` trailers as its
signal — those are `skip`/override escapes used only a handful of times. It
derives the level from a PATH + CONVENTIONAL-COMMIT heuristic
(`version_bump_heuristics.assess_surfaces`: public-API paths → minor, other
touched source → patch, `feat:` → minor, `fix:`/`perf:` → patch, `BREAKING`/`!`
→ major), honoring `Version-Bump: <surface>=skip` and explicit
`<surface>=<level>` trailers as overrides. So this bot calls the SAME
`assess_surfaces` the gate and the `--mode=apply` writer call — there is one
heuristic, imported, never duplicated — and bumps each surface's base version by
the level it returns.

Rollout is staged and this script is safe at every stage:
  --mode dry-run (default): compute and print what it WOULD assign; write
    nothing. Run this while PRs still hand-bump — it changes nothing about
    releases.
  --mode apply: write the configured version files in place (the historical
    "caller commits" shape, kept for callers that stage the commit themselves).
  --push: the hardened single-writer transaction — recompute from a fresh
    `origin/main`, write the files, commit with a `Version-Bump-Applied:`
    marker, and push with `--ff-only`, retrying (each retry recomputes from the
    new origin tip) so two near-simultaneous drains never lose or duplicate a
    version. This is what the workflow uses once flipped off dry-run.

It reuses the existing version machinery (versioning.json surfaces, the
`assess_surfaces` heuristic, version_at_base, write_version, bump_version) so
there is ONE source of truth for what a version file is, how a level is derived,
and how a level maps to a number.
"""

from __future__ import annotations

import argparse
import contextlib
import json
import re
import fnmatch
import os
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterable, Iterator

from gate_common import git_diff_names
from version_bump_surfaces import (
    LEVELS,
    Config,
    Surface,
    load_config,
    version_at_base,
    write_version,
)
from version_bump_heuristics import assess_surfaces, filter_generated
from version_bump_apply import bump_version

# The next drain starts after the commit carrying this marker, so an applied
# bump is never re-assigned.
APPLIED_MARKER = "Version-Bump-Applied"
BUMP_SUBJECT = "chore: bump versions"

# The dedicated branch the PR-route bumper (`--route pr`) pushes the bump to.
# A FIXED name (not per-run) is deliberate: it is the concurrency lock. Two
# near-simultaneous drains both target this one branch, and GitHub permits only
# one open PR per head branch, so the second drain's `pr create` fails and the
# run reports "pending" instead of opening a rival bump PR (the debounce
# concern). The bot solely owns this branch, so a force-push is safe.
BUMP_BRANCH = "release/version-bump"

# PR-route coalescing. Every merge to main used to open its own bump PR, and
# each bump PR then took a merge-queue validation slot of its own. A bump PR
# recomputes the whole range since the last marker, so one PR covers every
# merge before it. The drain therefore holds a NEW bump PR while other PRs are
# still waiting in the merge queue, up to this many minutes after the last
# bump landed. The pending-intent liveness grace sits above this window plus
# the drain cadence; the liveness alarm's own tests check that margin.
COALESCE_WINDOW_MINUTES = 120
# PR-route release spacing. Every bump PR that lands is tagged, and every tag
# runs the release build on the shared self-hosted Macs, where a release job
# outranks merge-queue work. The coalescing window above only holds while the
# merge queue is busy, so on a quiet queue a bump opened after every merge and
# main released every hour or two. This floor holds a NEW bump PR until this
# many minutes have passed since the last bump landed, whatever the queue holds.
# A release proven failed with no retry due uses a one-hour floor instead.
# Only `release_now` bypasses it. 0 disables it.
RELEASE_MIN_SPACING_MINUTES = 360
PLUGIN_PATCH_HOLD_MESSAGE = (
    "held: plugin-only patch (next other bump, 24 hours, or the 06:00 UTC drain)"
)


def is_plugin_only_patch(plan: list[Assignment]) -> bool:
    """Whether every pending assignment is the plugin's patch level."""
    return bool(plan) and all(
        assignment.surface == "plugin" and assignment.level == "patch"
        for assignment in plan
    )


PLUGIN_PATCH_MAX_HOLD_MINUTES = 24 * 60
PLUGIN_PATCH_DRAIN_HOUR_UTC = 6


def landed_intent_units(repo: Path, config: Config, base: str, head: str
                        ) -> list[tuple[int | None, dict[str, str]]]:
    """Each first-parent landed unit in `base..head` that carries a version
    level, oldest first, as `(landing committer epoch, {surface: level})`. The
    epoch is the unit's own landing commit (the merge, not the feature commit),
    None when it cannot be read."""
    units: list[tuple[int | None, dict[str, str]]] = []
    with _in_repo(repo):
        for unit_head in _undrained_units(repo, base, head):
            unit_base = _rev_parse(repo, f"{unit_head}^1")
            changed = filter_generated(
                git_diff_names(unit_base, unit_head), config.generated_globs,
            )
            levels = {
                v.surface.name: v.final_level
                for v in assess_surfaces(
                    config, changed, unit_base, unit_head, repo)
                if v.final_level != "none"
            }
            if not levels:
                continue
            stamp = _git(repo, "log", "-1", "--format=%ct", unit_head,
                         check=False).stdout.strip()
            units.append((int(stamp) if stamp.isdigit() else None, levels))
    return units


def oldest_intent_epoch(repo: Path, config: Config, base: str, head: str) -> int | None:
    """Landing time of the oldest unit in `base..head` that carries a version
    level. None when none does or a time cannot be read."""
    units = landed_intent_units(repo, config, base, head)
    return units[0][0] if units else None


def first_unheld_landing_epoch(repo: Path, config: Config, base: str,
                               head: str) -> int | None:
    """Landing time of the oldest unit in `base..head` whose effective level
    is anything but a plugin patch (the only intent this module holds)."""
    for epoch, levels in landed_intent_units(repo, config, base, head):
        if any(not (surface == "plugin" and level == "patch")
               for surface, level in levels.items()):
            return epoch
    return None


def plugin_patch_drain_due(oldest_epoch: int | None, now: int) -> bool:
    """Whether a held plugin-only patch is released now. It is when its oldest
    intent landed at least 24 hours ago, or when it landed before the most
    recent 06:00 UTC and that moment has passed. A bump that already applied
    the intent after that moment would have cleared it, so the same day never
    releases twice. A time that cannot be read releases (never hold blind)."""
    if oldest_epoch is None:
        return True
    if now - oldest_epoch >= PLUGIN_PATCH_MAX_HOLD_MINUTES * 60:
        return True
    day = now - now % 86400
    cutoff = day + PLUGIN_PATCH_DRAIN_HOUR_UTC * 3600
    if cutoff > now:
        cutoff -= 86400
    return oldest_epoch < cutoff


def coalesce_decision(*, other_queue_entries: int | None,
                      minutes_since_last_bump: int | None,
                      window_minutes: int, release_now: bool) -> tuple[bool, str]:
    """Whether to hold a new bump PR for now, and why, as `(hold, reason)`.

    The bump opens when any one of these holds: a release needs the number,
    coalescing is off, the merge queue has no entries other than the bump PR,
    or at least `window_minutes` have passed since the last bump landed. A
    fact that could not be read never holds the bump: an unreadable queue or
    an unknown last landing opens it, as the drain did before coalescing.
    """
    if release_now:
        return False, "a release needs the number now"
    if window_minutes <= 0:
        return False, "coalescing is off"
    if other_queue_entries is None:
        return False, "the merge queue could not be read"
    if other_queue_entries == 0:
        return False, "the merge queue has no other entries"
    if minutes_since_last_bump is None:
        return False, "no earlier bump landing to measure from"
    if minutes_since_last_bump >= window_minutes:
        return False, (f"the last bump landed {minutes_since_last_bump} min ago "
                       f"(window {window_minutes} min)")
    return True, (f"{other_queue_entries} other PR(s) in the merge queue and the "
                  f"last bump landed {minutes_since_last_bump} min ago; the bump "
                  f"opens once the queue drains or at {window_minutes} min")


def spacing_decision(*, minutes_since_last_bump: int | None,
                     spacing_minutes: int, release_now: bool) -> tuple[bool, str]:
    """Whether the release spacing holds a new bump PR, as `(hold, reason)`.

    It holds while the last verified bump landed under `spacing_minutes` ago,
    and it fails closed: with no verified landing to measure from it holds,
    because a bump that opens on a fact it could not read is a release the
    spacing never allowed. Only a release that needs the number or a spacing
    of 0 opens the bump without a verified landing."""
    if release_now:
        return False, "a release needs the number now"
    if spacing_minutes <= 0:
        return False, "release spacing is off"
    if minutes_since_last_bump is None:
        return True, ("no verified release-bot bump landing could be read, so "
                      "the spacing cannot be measured; dispatch version-at-land "
                      "with release_now to release")
    if minutes_since_last_bump >= spacing_minutes:
        return False, (f"the last bump landed {minutes_since_last_bump} min ago "
                       f"(release spacing {spacing_minutes} min)")
    return True, (f"the last bump landed {minutes_since_last_bump} min ago; "
                  f"releases are spaced at least {spacing_minutes} min apart, "
                  f"so the bump opens at {spacing_minutes} min (dispatch "
                  "version-at-land with release_now to release sooner)")


SPACING_ENV = "PULP_RELEASE_MIN_SPACING_MINUTES"


def parse_spacing_minutes(value: object, source: str = SPACING_ENV) -> int:
    """A release spacing in whole minutes: a non-negative integer, where 0 is
    the explicit opt-out. Anything else raises ValueError naming `source`, so a
    typo or a negative value never silently turns spacing off."""
    text = str(value).strip()
    if not re.fullmatch(r"[0-9]+", text):
        raise ValueError(
            f"{source} must be a whole number of minutes, 0 or more (0 turns "
            f"release spacing off); got {value!r}")
    return int(text)


def _spacing_arg(value: str) -> int:
    try:
        return parse_spacing_minutes(
            value, f"--release-spacing-minutes / {SPACING_ENV}")
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc


# The release bot's identity, as configure_release_bot_ssh_signing.sh sets it,
# and the pin of its SSH signing key(s). The spacing clock trusts a bump only
# when the key that signed it is one main pins: a name, an email or a marker
# line is text any commit can carry.
RELEASE_BOT_NAME = "pulp-release-bot"
RELEASE_BOT_EMAIL = "25807+danielraffel@users.noreply.github.com"
RELEASE_BOT_SIGNING_PIN = "tools/scripts/release_bot_signing.json"
VERIFIED_BUMP_SEARCH_LIMIT = 200


def _allowed_signers(repo: Path, ref: str) -> str | None:
    """An ssh allowed-signers body for the release-bot keys pinned at `ref`
    (read from the commit, never the working tree), or None when the pin is
    missing, unreadable or empty."""
    shown = _git(repo, "show", f"{ref}:{RELEASE_BOT_SIGNING_PIN}", check=False)
    if shown.returncode != 0:
        return None
    try:
        entries = json.loads(shown.stdout).get("ssh_signing_keys")
    except (json.JSONDecodeError, AttributeError):
        return None
    if not isinstance(entries, list):
        return None
    lines = []
    for entry in entries:
        key = entry.get("public_key") if isinstance(entry, dict) else None
        parts = key.split() if isinstance(key, str) else []
        if len(parts) < 2 or not re.fullmatch(r"[A-Za-z0-9+/=]+", parts[1]):
            return None
        lines.append(f'{RELEASE_BOT_NAME} namespaces="git" {parts[0]} {parts[1]}')
    return "\n".join(lines) + "\n" if lines else None


def _is_verified_bump(repo: Path, config: Config, sha: str,
                      signers_file: str) -> bool:
    """Whether `sha` is a bump the release bot made: a good signature from a
    pinned key, the bot as author and committer, the bump subject, and a change
    to at least one surface's version file."""
    shown = _git(repo, "-c", f"gpg.ssh.allowedSignersFile={signers_file}",
                 "log", "-1", "--format=%G?%x00%an%x00%ae%x00%cn%x00%ce%x00%s",
                 sha, check=False)
    fields = shown.stdout.rstrip("\n").split("\x00")
    if shown.returncode != 0 or len(fields) != 6:
        return False
    good, an, ae, cn, ce, subject = fields
    if (good != "G" or an != RELEASE_BOT_NAME or cn != RELEASE_BOT_NAME
            or ae != RELEASE_BOT_EMAIL or ce != RELEASE_BOT_EMAIL
            or subject != BUMP_SUBJECT):
        return False
    changed = _git(repo, "diff-tree", "--no-commit-id", "--name-only", "-r",
                   f"{sha}^1", sha, check=False)
    if changed.returncode != 0:
        return False
    version_files = {vf.path for surface in config.surfaces
                     for vf in surface.version_files}
    return bool(version_files & set(changed.stdout.split()))


def _verified_last_bump(repo: Path, config: Config, head: str) -> tuple[str, int] | None:
    """SHA and first-parent landing time of the newest verified release-bot
    bump on `head` (see `_is_verified_bump`). Marker commits
    that fail verification are skipped, never trusted. None when the key pin
    cannot be read or no verified bump is found."""
    signers = _allowed_signers(repo, head)
    if signers is None:
        return None
    markers = _git(repo, "log", "-E", "--grep", f"^{APPLIED_MARKER}:",
                   f"-{VERIFIED_BUMP_SEARCH_LIMIT}", "--format=%H", head,
                   check=False)
    if markers.returncode != 0:
        return None
    with tempfile.NamedTemporaryFile("w", suffix=".allowed_signers",
                                     encoding="utf-8") as handle:
        handle.write(signers)
        handle.flush()
        for sha in markers.stdout.split():
            if not _is_verified_bump(repo, config, sha, handle.name):
                continue
            landed = _first_parent_boundary(repo, sha, head)
            stamp = _git(repo, "log", "-1", "--format=%ct", landed,
                         check=False).stdout.strip()
            return (sha, int(stamp)) if stamp.isdigit() else None
    return None


def verified_last_bump_landing(repo: Path, config: Config, head: str) -> int | None:
    """Landing epoch of the newest verified release-bot bump."""
    bump = _verified_last_bump(repo, config, head)
    return bump[1] if bump else None


def release_spacing_epoch(repo: Path, config: Config, head: str,
                          landed: int | None, minutes: int) -> tuple[int | None, str]:
    """Shared drain/alarm deadline. Unknown release evidence never opens a bump.

    Failed SDK releases use a one-hour floor from landing, also after repeated
    failures. Plugin-only bumps keep the configured spacing.
    """
    if landed is None:
        return None, "no verified release-bot bump landing"
    bump = _verified_last_bump(repo, config, head)
    if bump is None or bump[1] != landed:
        return None, "unverified"
    sha, _ = bump
    sdk = next((s for s in config.surfaces if s.name == "sdk"), None)
    if sdk is None:
        return None, "unverified"
    with _in_repo(repo):
        version = _current_at_base(sha, sdk)
        previous = _current_at_base(f"{sha}^1", sdk)
    if not version or not previous:
        return None, "unverified"
    if version == previous:
        return landed + minutes * 60, "plugin-only"
    state, finished = _release_outcome(repo, "v" + version, landed)
    if state == "published":
        return landed + minutes * 60, state
    if state == "failed":
        return max(landed + 3600, finished), state
    return None, state


def _release_outcome(repo: Path, tag: str, landed: int) -> tuple[str, int]:
    """Read complete release evidence; reuse the reconciler's retry policy.

    Dispatches can name their target in jobs instead of head_branch. Read all
    runs since landing, including those dispatches, and hold on ambiguity.
    """
    import release_reconcile as rr

    full = os.environ.get("GITHUB_REPOSITORY", "")
    if not re.fullmatch(r"[\w.-]+/[\w.-]+", full):
        return "unverified", 0

    def api(path):
        pages = json.loads(_gh(repo, "api", "--paginate", "--slurp",
                               f"repos/{full}/{path}").stdout)
        if not isinstance(pages, list) or not pages:
            raise ValueError("missing pages")
        return pages

    def rows(path, key):
        pages = api(path)
        result = [row for page in pages for row in page[key]]
        if not pages or any(page["total_count"] != len(result) for page in pages):
            raise ValueError("incomplete collection")
        return result

    try:
        releases = [r for page in api("releases?per_page=100") for r in page]
        for rel in releases:
            if not isinstance(rel["draft"], bool):
                raise ValueError("invalid release")
            if rel["tag_name"] == tag and not rel["draft"]:
                return "published", 0
        created = datetime.fromtimestamp(landed, timezone.utc)
        runs = rows("actions/workflows/release-cli.yml/runs?per_page=100"
                    f"&created=%3E%3D{created:%Y-%m-%d}", "workflow_runs")
        jobs = {}
        selected = []
        for run in runs:
            if run["event"] not in ("push", "workflow_dispatch"):
                raise ValueError("unknown release event")
            target = run["head_branch"]
            if run["event"] == "workflow_dispatch" or target == tag:
                jobs[run["id"]] = rows(
                    f"actions/runs/{run['id']}/jobs?filter=all&per_page=100", "jobs")
            if run["event"] == "workflow_dispatch":
                targets = {m.group(0) for j in jobs[run["id"]]
                           for m in rr.SEMVER_IN_TEXT.finditer(j["name"])}
                if len(targets) != 1:
                    raise ValueError("ambiguous dispatch")
                target = targets.pop()
            if target == tag:
                selected.append(run)
        if not selected or any(r["status"] != "completed" for r in selected):
            return "pending", 0
        if any(r["conclusion"] not in rr.JOB_TERMINAL_FAILURE_CONCLUSIONS
               for r in selected):
            return "pending", 0
        if len({r["created_at"] for r in selected}) != len(selected):
            return "unverified", 0
        logs, timeouts = {}, {}
        for run in selected:
            current = jobs[run["id"]]
            if not current or not any(j["run_attempt"] == run["run_attempt"] for j in current):
                raise ValueError("missing attempt")
            for job in current:
                if job["status"] != "completed":
                    raise ValueError("unfinished job")
                if job["conclusion"] not in rr.JOB_TERMINAL_FAILURE_CONCLUSIONS:
                    continue
                check = rr._check_run_id(job)
                if check is None:
                    raise ValueError("missing timeout evidence")
                annotations = [a for page in api(
                    f"check-runs/{check}/annotations?per_page=100") for a in page]
                log = _gh(repo, "api", "--allow-escape-sequences",
                          f"repos/{full}/actions/jobs/{job['id']}/logs").stdout
                logs[job["id"]] = log
                timeouts[job["id"]] = rr.timeout_evidence(
                    [a["message"] for a in annotations] + [log])
        log_reader = lambda job_id: logs[job_id]
        timed_out = lambda job: timeouts.get(job["id"])
        failures = rr.latest_validation_failures(selected, jobs, log_reader, timed_out)
        failures += rr.repeated_failures(selected, jobs, log_reader)
        rerun, legs = rr.timeout_rerun_candidate(selected, jobs, timed_out)
        state = rr.TagState(tag, created, False, False, frozenset(),
                            tuple(r["status"] for r in selected), failures,
                            sum(r["event"] == "workflow_dispatch" for r in selected),
                            rerun_run_id=rerun, timed_out_legs=legs)
        # Ignore age, supersession and abandonment: none proves a failed release.
        decision = rr.decide(state, created, grace_minutes=0, max_age_hours=72,
                             max_attempts=rr.DEFAULT_MAX_ATTEMPTS)
        if decision.action not in (rr.CIRCUIT_OPEN, rr.ESCALATE):
            return "pending", 0
        completed = [rr.parse_ts(r["updated_at"]) for r in selected]
        if any(t.tzinfo is None or t < created for t in completed):
            return "unverified", 0
        finished = max(int(t.timestamp()) for t in completed)
        if releases != [r for page in api("releases?per_page=100") for r in page]:
            return "unverified", 0
        if runs != rows("actions/workflows/release-cli.yml/runs?per_page=100"
                        f"&created=%3E%3D{created:%Y-%m-%d}", "workflow_runs"):
            return "unverified", 0
        return "failed", finished
    except (OSError, subprocess.SubprocessError, ValueError, TypeError, KeyError,
            AttributeError, OverflowError):
        return "unverified", 0


def _other_merge_queue_entries(repo: Path, branch: str) -> int | None:
    """Merge-queue entries for `branch` that are not the bump PR, or None when
    the queue cannot be read (no repository identity, an API error, or a
    response without a queue)."""
    full = os.environ.get("GITHUB_REPOSITORY", "")
    owner, _, name = full.partition("/")
    if not owner or not name:
        return None
    query = ("query($owner:String!,$name:String!,$branch:String!){"
             "repository(owner:$owner,name:$name){mergeQueue(branch:$branch){"
             "entries(first:100){totalCount nodes{pullRequest{headRefName}}}}}}")
    done = _gh(repo, "api", "graphql", "-f", f"query={query}",
               "-F", f"owner={owner}", "-F", f"name={name}",
               "-F", f"branch={branch}", check=False)
    if done.returncode != 0:
        return None
    try:
        queue = json.loads(done.stdout)["data"]["repository"]["mergeQueue"]
        entries = queue["entries"]
        total = int(entries["totalCount"])
        bump = sum(1 for n in entries["nodes"]
                   if ((n or {}).get("pullRequest") or {}).get("headRefName")
                   == BUMP_BRANCH)
    except (KeyError, TypeError, ValueError):
        return None
    return max(0, total - bump)


def _minutes_since_last_bump(repo: Path, head: str, now: int) -> int | None:
    """Minutes since the last bump reached `head`'s first-parent chain: the
    commit that integrated the newest marker (the marker itself on the direct
    route). None when no marker exists."""
    marker = last_applied_marker(repo, head)
    if not marker:
        return None
    landed = _first_parent_boundary(repo, marker, head)
    stamp = _git(repo, "log", "-1", "--format=%ct", landed, check=False).stdout.strip()
    if not stamp.isdigit():
        return None
    return max(0, (now - int(stamp)) // 60)


@dataclass(frozen=True)
class Assignment:
    surface: str
    level: str
    current: str
    assigned: str


def _current_at_base(base: str, surface: Surface) -> str | None:
    """The surface's version at `base` — the value the assignment bumps FROM.

    Reads the drain-window base (the last processed commit), NOT HEAD. Reading
    HEAD would be self-referential: any version-file edit already inside the
    range (a hand-bump during the transition, or the bot's own prior partial
    apply) would be read back as the "current" value and bumped a second time.
    The base is the last state the bot already accounted for, so bumping from it
    is idempotent. Mirrors `version_bump_apply.apply_bumps`, which computes its
    target from `version_at_base` for the same reason.
    """
    for vf in surface.version_files:
        cur = version_at_base(base, vf)
        if cur:
            return cur
    return None


def plan_assignments(config: Config, changed: list[str], base: str, head: str,
                     repo: Path) -> list[Assignment]:
    """For each surface the heuristic says needs a bump, what version to assign.

    Delegates the level decision to `assess_surfaces` — the identical pipeline
    the version-bump gate and the `--mode=apply` writer use — so the bot's
    assignment cannot drift from what a hand-bump would have written. A surface
    whose `final_level` is `none` (no meaningful touched source, or an explicit
    `Version-Bump: <surface>=skip`) gets no assignment.
    """
    verdicts = assess_surfaces(config, changed, base, head, repo)
    out: list[Assignment] = []
    for v in verdicts:
        if v.final_level == "none":
            continue
        # Bump FROM the base version, not the HEAD read that assess_surfaces
        # stored on the verdict (see _current_at_base). Fall back to the HEAD
        # read only when the file did not exist at base.
        current = _current_at_base(base, v.surface)
        if current is None:
            current = v.current_version
        if not current:
            continue
        out.append(Assignment(v.surface.name, v.final_level, current,
                              bump_version(current, v.final_level)))
    return out


# ── Git helpers ────────────────────────────────────────────────────────────

def _git(repo: Path, *args: str, check: bool = True,
         env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", "-C", str(repo), *args],
        check=check, capture_output=True, text=True, encoding="utf-8", env=env,
    )


def _rev_parse(repo: Path, ref: str) -> str:
    return _git(repo, "rev-parse", ref).stdout.strip()


@contextlib.contextmanager
def _in_repo(repo: Path) -> Iterator[None]:
    """Run the block with the process cwd set to `repo`, restoring it after.

    The level derivation (`git_diff_names`, `assess_surfaces`, `version_at_base`)
    runs git in the process cwd — correct for the CLI, whose cwd is the repo,
    but `apply_and_push` drives an arbitrary clone dir, so the plan must be
    computed there. Scoped narrowly around plan computation only."""
    prev = os.getcwd()
    os.chdir(repo)
    try:
        yield
    finally:
        os.chdir(prev)


def last_applied_marker(repo: Path, ref: str) -> str | None:
    """Newest commit reachable from `ref` carrying a `Version-Bump-Applied`
    marker — the last state this bot already processed. None if none exists."""
    # Anchor to the trailer form (`Version-Bump-Applied:` at line start) so a
    # stray mention of the string in some other commit body is not mistaken for
    # a marker.
    out = _git(repo, "log", "-E", "--grep", f"^{APPLIED_MARKER}:",
               "-1", "--format=%H", ref, check=False)
    sha = out.stdout.strip()
    return sha or None


def drain_base(repo: Path, head: str, fallback: str | None = None) -> str:
    """The exclusive start of the drain range: the last applied marker if one
    exists (the authoritative "already processed up to here"); otherwise the
    caller's `fallback` (e.g. a push event's `before` SHA) when it is a valid,
    reachable ancestor; otherwise the commit before `head`. Bounded, non-empty."""
    marker = last_applied_marker(repo, head)
    if marker:
        return marker
    if fallback:
        ok = _git(repo, "merge-base", "--is-ancestor", fallback, head, check=False)
        if ok.returncode == 0:
            return fallback
    return f"{head}~1"


def _is_on_first_parent_chain(repo: Path, candidate: str, head: str) -> bool:
    """Whether ``candidate`` is a first-parent ancestor of ``head``."""
    chain = _git(repo, "rev-list", "--first-parent", head).stdout.splitlines()
    return candidate in chain


def _first_parent_boundary(repo: Path, base: str, head: str) -> str:
    """Map a PR-route marker commit to its first-parent integration commit.

    A version-bump PR's marker lives on the PR source commit, while protected
    main records a merge commit whose second parent is that source commit. If
    we started per-PR assessment directly at the source commit, the merge that
    integrated the already-applied version files would look like fresh plugin
    work and be bumped again. Return that integration merge as the boundary.

    Direct-route markers already live on main's first-parent chain and pass
    through unchanged.
    """
    base_sha = _rev_parse(repo, base)
    if _is_on_first_parent_chain(repo, base_sha, head):
        return base_sha

    candidates = _git(
        repo, "rev-list", "--first-parent", "--reverse", f"{base_sha}..{head}",
    ).stdout.splitlines()
    for candidate in candidates:
        if _git(repo, "merge-base", "--is-ancestor", base_sha, candidate,
                check=False).returncode == 0:
            return candidate
    return base_sha


def _undrained_units(repo: Path, base: str, head: str) -> list[str]:
    """First-parent units of `head` that the marker at `base` did not account for.

    A PR-route bump is cut from the main tip of its drain (the marker commit's
    parent) but can land several merges later: it stays open through its own
    checks and the merge queue while other PRs merge. Those intervening merges
    sit BEFORE the bump's integration merge on the first-parent chain, yet the
    bump never assessed them. Starting after the integration merge would drop
    their version intent permanently, so the window starts after the cut point
    instead and skips only the integration merge itself, whose diff is the
    version bump. A bump that lands with nothing merged in between yields the
    same window as starting after its integration merge.
    """
    boundary = _first_parent_boundary(repo, base, head)
    base_sha = _rev_parse(repo, base)
    start = boundary
    if boundary != base_sha:
        cut = _git(repo, "rev-parse", "--verify", "--quiet", f"{base_sha}^1",
                   check=False).stdout.strip()
        if cut and _is_on_first_parent_chain(repo, cut, head):
            start = cut
    units = _git(
        repo, "rev-list", "--first-parent", "--reverse", f"{start}..{head}",
    ).stdout.splitlines()
    return [u for u in units if start == boundary or u != boundary]


def plan_for_range(repo: Path, config: Config, base: str, head: str) -> list[Assignment]:
    """Concrete plan over a drain window, assessed one landed unit at a time.

    Each commit on protected main's first-parent chain represents one direct
    push or one merged PR. Assess its introduced diff and its own unique commit
    range together, then retain the highest required level per surface across
    the whole undrained window. This boundary is release-critical: applying
    ``Version-Bump: sdk=skip`` from one PR to the aggregate multi-PR range would
    otherwise suppress real SDK work in a later PR and strand that release.

    The final assignment still bumps each surface exactly once FROM its version
    at `base` (see `_current_at_base`), preserving the existing highest-wins
    drain semantics.

    The drain range's `base` is supplied by `drain_base` (the last
    `Version-Bump-Applied` marker, or the caller's fallback), so the window is
    exactly what this bot has not yet accounted for."""
    unit_heads = _undrained_units(repo, base, head)

    highest: dict[str, str] = {}
    for unit_head in unit_heads:
        unit_base = _rev_parse(repo, f"{unit_head}^1")
        changed = filter_generated(
            git_diff_names(unit_base, unit_head), config.generated_globs,
        )
        for verdict in assess_surfaces(
                config, changed, unit_base, unit_head, repo):
            level = verdict.final_level
            if level == "none":
                continue
            previous = highest.get(verdict.surface.name, "none")
            if LEVELS.index(level) > LEVELS.index(previous):
                highest[verdict.surface.name] = level

    assignments: list[Assignment] = []
    for surface in config.surfaces:
        level = highest.get(surface.name)
        if level is None:
            continue
        current = _current_at_base(base, surface)
        if current is None:
            current = _current_at_base(head, surface)
        if not current:
            continue
        assignments.append(Assignment(
            surface.name, level, current, bump_version(current, level),
        ))
    return assignments


# The GPU/Vellum handoff ledger and the receipt that binds itself to that
# ledger's exact bytes. Named once because both the regenerator entry below and
# the churn guard beside it address this pair specifically.
_GPU_LEDGER = "docs/status/gpu-vellum-handoff.yaml"
_GPU_RECEIPT = "docs/validation/gpu-handoff-provenance/receipt.json"
_GPU_LEDGER_PAIR = (_GPU_LEDGER, _GPU_RECEIPT)

# Derived files that embed a version this bot writes, and so go stale the
# instant it writes one. Each entry regenerates itself from the tree, so the
# bot refreshes them rather than leaving a human to notice the breakage.
_DERIVED_REGENERATORS: list[tuple[tuple[str, ...], list[str]]] = [
    # Embeds the plugin surface's version and catalog_version. Left stale, the
    # Vellum freeze gate fails on the bump commit itself — so every bump PR
    # stalled until a human ran this by hand, which meant releases stopped by
    # default rather than on purpose.
    (
        ("docs/status/pulp-tooling-disposition.json",),
        [sys.executable, "tools/scripts/pulp_tooling_disposition.py", "--write"],
    ),
    # The GPU/Vellum handoff ledger and its published receipt pin 90-odd Pulp
    # paths to an exact revision, so every commit touching one of them staled
    # the pair. Re-pinning that by hand in each PR made two generated files a
    # serialization point: ~148 non-merge commits in 25 days changed only these
    # two, and they collided on the server, where the local merge driver cannot
    # run. The bump commit already advances main by itself, so it is the one
    # place a re-pin costs nobody a rebase — carrying it here is what lets an
    # ordinary PR stop re-pinning at all. `--receipt` is not optional: the
    # receipt binds itself to the ledger's exact bytes, so regenerating one
    # without the other leaves the receipt naming a source that no longer
    # exists.
    (
        _GPU_LEDGER_PAIR,
        [sys.executable, "tools/scripts/gpu_handoff_provenance.py", "write", "--receipt"],
    ),
    # CHANGELOG.md is rendered from the tag graph. A separate post-tag PR per
    # release would pay the required gate a second time for one docs file, so
    # the bump carries it: each bump renders every tag cut so far, which puts
    # the newest release on main with the next bump.
    (
        ("CHANGELOG.md",),
        ["shipyard", "changelog", "regenerate"],
    ),
]


def _drop_receipt_churn(repo: Path) -> None:
    """Undo a receipt rewrite that only restamps `source_commit`.

    `gpu_handoff_provenance.py write --receipt` always rewrites the receipt's
    `source_commit` to the commit it regenerated from, even when it reports
    that the ledger's rows did not move. On the bump path that means every bump
    commit — roughly four a day — would carry a receipt-only diff describing a
    re-pin that did not happen, and the bot's bump PR would then go DIRTY on
    github.com against any open PR that touched the receipt: exactly the
    collision moving the re-pin here was meant to end.

    `gpu_handoff_provenance.py resolve` already classifies this shape as CHURN
    and keeps HEAD's bytes rather than committing it. This mirrors that
    verdict's two conditions — the regenerated ledger is byte-identical to the
    committed one, and the committed receipt already binds it — and restores
    the receipt when both hold. It deliberately does not change the
    regenerator's own semantics: `write --receipt` keeps restamping, and only
    this caller declines to carry the result.

    Best-effort like its caller: this runs inside a bump the bot must be able
    to finish, so any failure leaves the regenerated receipt in place (a churn
    diff, which is the pre-existing behaviour) rather than aborting.
    """
    try:
        # Imported here, not at module scope, so a missing or broken provenance
        # module degrades to the churn diff instead of breaking every bump. The
        # import is also what keeps the binding rule in ONE place: duplicating
        # the sha256 comparison here would be a second copy free to drift from
        # the one `resolve` decides by.
        from gpu_handoff_provenance import LEDGER_SENTINEL, binding_proof

        # Condition 1: regeneration left the ledger exactly as HEAD has it.
        # (The index equals HEAD for this path — the caller has staged nothing
        # yet — so a clean `status` is a byte-identity claim about HEAD.)
        status = subprocess.run(
            ["git", "status", "--porcelain", "--", _GPU_LEDGER],
            cwd=repo, capture_output=True, text=True, encoding="utf-8", check=True,
        )
        if status.stdout.strip():
            return

        # Condition 2: the receipt HEAD already carries binds that ledger, so
        # rewriting it would move nothing but `source_commit`.
        head_receipt = subprocess.run(
            ["git", "show", f"HEAD:{_GPU_RECEIPT}"],
            cwd=repo, capture_output=True, text=True, encoding="utf-8", check=True,
        ).stdout
        ledger_text = (repo / _GPU_LEDGER).read_text(encoding="utf-8")
        if LEDGER_SENTINEL in head_receipt:
            return
        binds, _, _ = binding_proof(ledger_text, head_receipt)
        # A True that cannot be False is not evidence: prove the comparison
        # discriminates on this exact input before acting on it.
        control, _, _ = binding_proof(ledger_text + "\n", head_receipt)
        if not binds or control:
            return

        subprocess.run(
            ["git", "checkout", "--", _GPU_RECEIPT],
            cwd=repo, capture_output=True, check=True,
        )
    except Exception:  # noqa: BLE001 - best-effort; a bump must still finish
        return


def _failure_tail(error: BaseException, limit: int = 5) -> str:
    """The last few lines a failed regenerator wrote, for the bump's log."""
    if isinstance(error, subprocess.CalledProcessError):
        raw = error.stderr or error.stdout or b""
        text = raw.decode("utf-8", "replace") if isinstance(raw, bytes) else str(raw)
        lines = [line for line in text.strip().splitlines() if line.strip()]
        if not lines:
            return f" (exit {error.returncode}, no output)"
        return f" (exit {error.returncode}): " + " | ".join(lines[-limit:])
    return f" ({error})"


def _refresh_derived(repo: Path) -> list[str]:
    """Regenerate files that embed a version, returning those that changed.

    Best-effort by design: a regenerator that fails must not abort a bump that
    is otherwise correct, because the bot is the single writer for versions and
    a wedged bot stops all releases. A failure here leaves the derived file
    stale, which is exactly the pre-existing behaviour and is caught downstream
    by the same gate that caught it before — but it prints which regenerator
    failed, so a stale file afterwards is diagnosable from the run log instead
    of being indistinguishable from one nothing ever tried to refresh."""
    refreshed: list[str] = []
    for paths, command in _DERIVED_REGENERATORS:
        # A repo that does not carry this derived file is not a failure to
        # report: the fixture repos these functions are tested against declare
        # only the surfaces they care about, and a regenerator whose subject is
        # absent has nothing to say.
        if not (repo / paths[0]).exists():
            continue
        try:
            subprocess.run(command, cwd=repo, check=True, capture_output=True)
        except (subprocess.CalledProcessError, OSError) as error:
            # Best-effort, but never silent: a stale derived file after a bump
            # is only diagnosable if the run log names which regenerator did
            # not run AND why. The regenerator's output is captured, so without
            # its last lines here the cause is lost with the process.
            print(
                f"version-at-land: derived regenerator failed, leaving "
                f"{', '.join(paths)} stale: {' '.join(command)}"
                f"{_failure_tail(error)}",
                file=sys.stderr,
            )
            continue
        if paths == _GPU_LEDGER_PAIR:
            _drop_receipt_churn(repo)

        # Only report a path as edited when its content actually moved; these
        # regenerators are idempotent, so an unchanged file is the norm. Asked
        # per path rather than for the group, because one regenerator can move
        # the ledger and leave the receipt byte-identical.
        for path in paths:
            status = subprocess.run(
                ["git", "status", "--porcelain", "--", path],
                cwd=repo, capture_output=True, text=True, encoding="utf-8",
            )
            if status.stdout.strip():
                refreshed.append(path)
    return refreshed


# The surface whose version `pulp upgrade --notes` compares against: migration
# notes are keyed to the CLI that ships with the SDK.
MIGRATION_NOTES_SURFACE = "sdk"


def _fold_migration_notes(repo: Path, plan: list[Assignment]) -> list[str]:
    """Fold docs/migrations/unreleased/ into the note for the SDK version
    this bump assigns, returning the paths that changed.

    A pull request cannot know which version it ships in, so its migration
    note waits in unreleased/ until the bump that assigns that version. Best-
    effort like the regenerators: a failure leaves the notes in unreleased/,
    where the next SDK bump folds them, rather than stopping the release."""
    sdk = next((a for a in plan if a.surface == MIGRATION_NOTES_SURFACE), None)
    if sdk is None:
        return []
    try:
        from fold_migration_notes import fold, shipped_version
        # The release tags decide which release a note's change already
        # shipped in; a clone that lacks the newest tag folds that note into
        # this bump's version, the behaviour before tags were consulted.
        _git(repo, "fetch", "--quiet", "--tags", "origin", check=False)
        return fold(repo, sdk.assigned, lambda rel: shipped_version(repo, rel))
    except (Exception, SystemExit) as error:  # noqa: BLE001 - a bump must still finish
        print(
            f"version-at-land: could not fold docs/migrations/unreleased/ into "
            f"v{sdk.assigned}.md; the notes stay unreleased until the next SDK "
            f"bump: {error}",
            file=sys.stderr,
        )
        return []


# What `agent_capability_manifest.py --assign-pending` may rewrite: the counter
# constants, the installed snapshot, the surface ledger's meta file (which holds
# its counter), and new history entry files. Matched as fnmatch globs.
CAPABILITY_SCRIPT = "tools/scripts/agent_capability_manifest.py"
CAPABILITY_ASSIGNED_PATHS = (
    CAPABILITY_SCRIPT,
    "docs/status/agent-capabilities.json",
    "docs/status/agent-capability-surface/meta.json",
    "tools/agent-capabilities/history/*.json",
)
# Everything a capability `--write` can touch. An assignment that moved any of
# these outside CAPABILITY_ASSIGNED_PATHS found drift on main (a header record
# or fingerprint the tree no longer matches), which is not the bump's to carry:
# it is discarded and the counters stay pending.
CAPABILITY_RECORD_PATHS = (
    CAPABILITY_SCRIPT,
    "docs/status/agent-capabilities.json",
    "docs/status/agent-capability-surface",
    "tools/agent-capabilities/history",
    "tools/agent-capabilities/fingerprints",
    "test/test_agent_capability_compile.cpp",
)


# --assign-pending regenerates the manifest, surface ledger and history, which
# takes seconds; a hung run must not hold the bump that releases everything else.
CAPABILITY_ASSIGN_TIMEOUT_SECS = 300


def _restore_capability_records(repo: Path) -> None:
    """Put every capability record back as HEAD has it, new files included."""
    # One path at a time: a pathspec the tree does not track would make a
    # combined checkout restore nothing.
    for path in CAPABILITY_RECORD_PATHS:
        subprocess.run(["git", "checkout", "--", path], cwd=repo, capture_output=True)
        subprocess.run(["git", "clean", "-fq", "--", path], cwd=repo, capture_output=True)


def _assign_capability_counters(repo: Path, plan: list[Assignment]) -> list[str]:
    """Assign the agent-capability counters a pending tree carries.

    Branches change capability material and leave `MANIFEST_REVISION` /
    `SURFACE_INVENTORY_VERSION` at the base value, so no two branches contend
    for the next integer. The SDK bump is the first point the change is
    released, so it advances each pending counter by one. Best-effort like the
    regenerators: a failure leaves the counters pending, and the release tag
    guard (`--require-assigned`) withholds the SDK tag until a bump assigns
    them."""
    if not any(a.surface == MIGRATION_NOTES_SURFACE for a in plan):
        return []
    if not (repo / CAPABILITY_SCRIPT).is_file():
        return []
    try:
        subprocess.run([sys.executable, CAPABILITY_SCRIPT, "--assign-pending"],
                       cwd=repo, check=True, capture_output=True,
                       timeout=CAPABILITY_ASSIGN_TIMEOUT_SECS)
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired, OSError) as error:
        print(f"version-at-land: could not assign pending capability counters; "
              f"they stay pending{_failure_tail(error)}", file=sys.stderr)
        _restore_capability_records(repo)
        return []
    status = subprocess.run(["git", "status", "--porcelain", "--untracked-files=all", "--",
                             *CAPABILITY_RECORD_PATHS],
                            cwd=repo, capture_output=True, text=True, encoding="utf-8").stdout
    moved = [line[3:] for line in status.splitlines() if line.strip()]
    stray = [path for path in moved
             if not any(fnmatch.fnmatchcase(path, pattern) for pattern in CAPABILITY_ASSIGNED_PATHS)]
    if stray:
        print("version-at-land: could not assign pending capability counters; they stay "
              "pending: the assignment also rewrote " + ", ".join(sorted(stray)[:5])
              + (" ..." if len(stray) > 5 else "")
              + ", which means main's capability records are not fresh "
              "(run agent_capability_manifest.py --check on main)", file=sys.stderr)
        _restore_capability_records(repo)
        return []
    return moved


def _write_plan(repo: Path, config: Config, plan: list[Assignment]) -> list[str]:
    surfaces_by_name: dict[str, Surface] = {s.name: s for s in config.surfaces}
    edited: list[str] = []
    for a in plan:
        for vf in surfaces_by_name[a.surface].version_files:
            if write_version(repo, vf, a.assigned):
                edited.append(vf.path)
    # Only when a version actually moved — regenerating on a no-op plan would
    # sweep unrelated drift into a bump commit.
    if edited:
        edited.extend(_fold_migration_notes(repo, plan))
        edited.extend(_assign_capability_counters(repo, plan))
        edited.extend(_refresh_derived(repo))
    return edited


def paths_outside_writer_allowlist(config: Config, paths: Iterable[str]) -> list[str]:
    """The paths the release writer is not allowed to touch, sorted.

    The single definition of "a bump-only path set": the writer checks its own
    edits against it, and CI checks a candidate bump's diff against it. An
    empty allowlist approves nothing, so every path is outside it.
    """
    allowed = tuple(config.writer_allowed_globs)
    return sorted({path for path in paths
                   if not any(fnmatch.fnmatchcase(path, pattern)
                              for pattern in allowed)})


def has_applied_marker(message: str) -> bool:
    """True when `message` carries the `Version-Bump-Applied:` trailer line."""
    return any(line.startswith(f"{APPLIED_MARKER}: ")
               for line in message.splitlines())


def _validate_writer_paths(config: Config, edited: list[str], repo: Path | None = None) -> None:
    """Fail closed if a privileged release commit would contain an unapproved path.

    The writer runs with contents:write. Its own allowlist is therefore a
    defense-in-depth boundary, independent of the workflow's shell and of any
    GitHub ruleset configuration. An empty allowlist is rejected rather than
    silently falling back to a broad generated-glob filter.
    """
    if not tuple(config.writer_allowed_globs):
        raise RuntimeError("version-at-land: writer allowlist is empty")
    changed = set(edited)
    if repo is not None:
        status = subprocess.run(
            ["git", "status", "--porcelain", "--untracked-files=all"],
            cwd=repo, check=True, capture_output=True, text=True, encoding="utf-8",
        ).stdout.splitlines()
        # Porcelain v1 uses a two-column status followed by a path. The writer
        # never enables rename detection, so the final field is the path we
        # must authorize (including deleted generated files).
        changed.update(line[3:] for line in status if len(line) >= 4)
    unexpected = paths_outside_writer_allowlist(config, changed)
    if unexpected:
        raise RuntimeError(
            "version-at-land: refusing to write unapproved release paths: "
            + ", ".join(unexpected))


# ── Hardened single-writer push transaction ─────────────────────────────────

def apply_and_push(
    repo: Path,
    config: Config,
    remote: str = "origin",
    branch: str = "main",
    max_retries: int = 3,
    fallback_base: str | None = None,
    on_before_push: Callable[[int], None] | None = None,
) -> tuple[str, list[Assignment]]:
    """Recompute from a fresh `remote/branch`, write + commit the bump with a
    `Version-Bump-Applied` marker, and push `--ff-only`; retry on rejection.

    Returns `(status, plan)` where status is one of:
      "noop"    — no intent in the drained range; nothing pushed.
      "applied" — a bump commit was pushed to `remote/branch`.
      "exhausted" — every attempt lost the `--ff-only` race (should not happen
                    in practice; surfaced so the caller can fail loudly).

    Correctness under concurrency rests on three things:
      1. `--ff-only` — a second writer that advanced the branch between our
         recompute and our push is rejected, never silently clobbered (the
         `git push origin HEAD:main` bug in the deleted intent-bump workflow).
      2. recompute-per-attempt — each retry re-syncs to the new tip, so the
         drain range now starts AFTER the winner's marker and collapses to
         empty → we no-op instead of double-bumping.
      3. the `Version-Bump-Applied` marker — the next drain (and our own reruns)
         start after it, so an already-assigned range is never reprocessed.

    `on_before_push` is a test seam (advance the remote to force a non-ff race);
    production leaves it None.
    """
    for attempt in range(max_retries + 1):
        _git(repo, "fetch", "--quiet", remote, branch)
        head = _rev_parse(repo, f"{remote}/{branch}")
        # Hard-sync the working tree to the fetched tip so read_version sees the
        # authoritative current numbers. Ephemeral CI checkout — safe to reset.
        _git(repo, "reset", "--hard", head)

        base = drain_base(repo, head, fallback_base)
        # plan_for_range's level derivation runs git in the process cwd; drive
        # it in the clone dir this transaction owns.
        with _in_repo(repo):
            plan = plan_for_range(repo, config, base, head)
        if not plan:
            return "noop", []

        edited = _write_plan(repo, config, plan)
        if not edited:
            # Intent declared but files already at/above target (a prior run
            # committed but the marker walk missed it). Treat as done, not a
            # spurious empty commit.
            return "noop", plan
        _validate_writer_paths(config, edited, repo)

        # Stage ONLY the version files we edited (never `git add -A` — this repo
        # carries a submodule gitlink that a blanket add would re-stage).
        _git(repo, "add", "--", *dict.fromkeys(edited))
        _git(repo, "commit", "--no-verify", "-m", _bump_message(plan, base, head, edited))

        if on_before_push is not None:
            on_before_push(attempt)

        # No `--force`: `git push` refuses a non-fast-forward update by
        # default, which IS the `--ff-only` guarantee — a racing writer that
        # advanced `branch` after our recompute is rejected here, never
        # clobbered.
        pushed = _git(repo, "push", "--porcelain",
                      remote, f"HEAD:{branch}", check=False)
        if pushed.returncode == 0:
            return "applied", plan

        # Surface git's real rejection. Without this the caller only prints the
        # generic "branch kept moving" summary, so a NON-race rejection — a
        # branch ruleset (e.g. GH006 "Changes must be made through the merge
        # queue"), a permission/auth failure, a hook — is indistinguishable from
        # a genuine fast-forward race and effectively invisible. The retry loop
        # below still treats every failure as a lost race; this only makes the
        # cause diagnosable in the run log.
        detail = (pushed.stderr or pushed.stdout or "").strip()
        sys.stderr.write(
            f"version-at-land: push attempt {attempt} rejected "
            f"(exit {pushed.returncode}){':' if detail else '.'}\n")
        if detail:
            sys.stderr.write(f"{detail}\n")

        # Non-fast-forward (someone else advanced the branch) — discard our
        # local bump commit and retry from the new tip.
        _git(repo, "reset", "--hard", head)
    return "exhausted", []


# ── PR-route transaction (merge-queue compatible) ───────────────────────────

def _gh(repo: Path, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["gh", *args],
        cwd=str(repo), check=check, capture_output=True, text=True, encoding="utf-8",
    )


def _bump_message(plan: list[Assignment], base: str, head: str,
                  edited: list[str] = ()) -> str:
    summary = "; ".join(f"{a.surface} {a.current}->{a.assigned} ({a.level})"
                        for a in plan)
    trailers = f"{APPLIED_MARKER}: {head}\n"
    if any(path in CAPABILITY_ASSIGNED_PATHS for path in edited):
        # The bump rewrites files the agent-capabilities skill owns; assigning
        # a counter is mechanical, not a decision the skill should record.
        trailers += ('Skill-Update: skip skill=agent-capabilities '
                     'reason="version-at-land assigned pending capability counters"\n')
    return (
        f"{BUMP_SUBJECT}\n\n"
        f"Assigned from Version-Bump intent on {base[:12]}..{head[:12]}.\n"
        f"{summary}\n\n"
        f"{trailers}"
    )


def _semver(v: str) -> tuple[int, ...]:
    return tuple(int(x) for x in v.split(".") if x.isdigit())


def _strictly_increasing(repo: Path, config: Config, plan: list[Assignment],
                         head: str) -> list[Assignment]:
    """Keep only assignments that STRICTLY raise the surface's version at `head`.
    `write_version` writes its target unconditionally, so a plan computed from a
    stale base (a slow or racing drain) could otherwise write a number <= what
    already landed — a version REGRESSION, not a no-op. Comparing each
    assignment against the fresh-head value drops any already-satisfied surface,
    so a stale replay collapses to nothing instead of walking a version
    backward. This is the real double-bump / regression guard (independent of
    whether the `Version-Bump-Applied` marker survives a merge)."""
    surfaces = {s.name: s for s in config.surfaces}
    kept: list[Assignment] = []
    with _in_repo(repo):
        for a in plan:
            cur = _current_at_base(head, surfaces[a.surface])
            if cur is None:
                # No readable version file for this surface at head — cannot
                # PROVE the assignment advances it. Fail closed (drop it) rather
                # than fall back to the stale base value and keep a phantom
                # assignment that _write_plan might then no-op.
                sys.stderr.write(
                    f"version-at-land: skip {a.surface} — no readable version at "
                    f"head to compare against (fail-closed).\n")
                continue
            if _semver(a.assigned) > _semver(cur):
                kept.append(a)
            else:
                sys.stderr.write(
                    f"version-at-land: skip {a.surface} — assigned {a.assigned} "
                    f"does not exceed current {cur} at head (stale drain).\n")
    return kept


def _bump_pr_covers(repo: Path, number: str, head: str) -> bool | None:
    """Will the open bump PR carry the intent of the merge at `head`?

    `True`  — its branch already contains `head`, so deferring is safe.
    `False` — it was cut BEFORE `head`, so it does not carry this merge's
              intent; the drain that runs after it lands must bump it.
    `None`  — unknown (query failed); treat as unsafe, never as safe.

    Deferral must not assume the open bump PR represents the deferring merge: a
    bump PR opened EARLIER lands carrying only its own range. When a drain
    started after that landing, the skipped intent was never recovered: on
    2026-09-03 `tools/rack/**` changed, #8041 (cut
    before it) merged without it, and main stayed at VERSION 0.829.0 with the
    newest tag pointing at a commit that predates the change. Because Forge pins
    Pulp by exact SHA and validates the SHA resolves to a released tag, such a
    change can never be adopted downstream at all.
    """
    res = _gh(repo, "pr", "view", number, "--json", "headRefOid", check=False)
    if res.returncode != 0:
        return None
    try:
        tip = (json.loads(res.stdout or "{}") or {}).get("headRefOid")
    except json.JSONDecodeError:
        return None
    if not tip:
        return None
    probe = _git(repo, "merge-base", "--is-ancestor", head, tip, check=False)
    return probe.returncode == 0


# Check-run conclusions and status-context states that mean a required check
# will not go green on this head without a new commit or a manual re-run.
_DEAD_CHECK_STATES = frozenset({
    "FAILURE", "CANCELLED", "TIMED_OUT", "ACTION_REQUIRED", "STARTUP_FAILURE",
    "ERROR",
})

_LIVENESS_QUERY = (
    "query($owner:String!,$name:String!,$number:Int!){"
    "repository(owner:$owner,name:$name){pullRequest(number:$number){"
    "state isDraft isInMergeQueue autoMergeRequest{enabledAt} "
    "timelineItems(first:1,itemTypes:[REMOVED_FROM_MERGE_QUEUE_EVENT]){"
    "nodes{__typename}} "
    "commits(last:1){nodes{commit{statusCheckRollup{"
    "contexts(first:100){pageInfo{hasNextPage} nodes{__typename "
    "... on CheckRun{name conclusion startedAt "
    "isRequired(pullRequestNumber:$number)} "
    "... on StatusContext{context state createdAt "
    "isRequired(pullRequestNumber:$number)}}}}}}}}}}")


def _failed_required_check(contexts: list[dict]) -> str | None:
    """The first required check whose newest run on the head is dead, if any.

    A re-run adds a second run under the same name, so only the newest run of
    each name decides: a cancelled run that was re-run and is now pending or
    green does not make the PR a dead end."""
    newest: dict[str, tuple[str, str]] = {}
    for c in contexts:
        if not isinstance(c, dict) or c.get("isRequired") is not True:
            continue
        name = c.get("name") or c.get("context") or ""
        state = c.get("conclusion") or c.get("state") or ""
        when = c.get("startedAt") or c.get("createdAt") or ""
        if name not in newest or when >= newest[name][0]:
            newest[name] = (when, state)
    for name, (_, state) in newest.items():
        if state in _DEAD_CHECK_STATES:
            return f"required check '{name}' concluded {state.lower()}"
    return None


_VERDICT_LAST_LINE = re.compile(
    r"^\s*verdict:\s*(APPROVE|HOLD)\s+head:\s*((?:[0-9a-f]{64}|[0-9a-f]{40}))\s*$", re.I)


# Verdict comments count only from the App that posts them. The repository is
# public, so any account can write `verdict: HOLD head:<sha>`; trusting it would
# let an outsider make heal recut every bump PR. `gh` reports the App login
# without the `[bot]` suffix, the REST API with it. The ghapp session stamp is
# a second, independent mark that the comment went through the review path.
_VERDICT_AUTHORS = frozenset({"shipyard-local", "shipyard-local[bot]",
                              "app/shipyard-local"})
_SESSION_STAMP = re.compile(r"<!--\s*session:[^>]*-->")


def _head_hold(repo: Path, number: str) -> bool | None:
    """Does the bump PR's CURRENT head carry an explicit reviewer HOLD?

    Only comments by the verdict App that carry the session stamp count. A review comment ends with `verdict: HOLD head:<sha>` or `verdict: APPROVE
    head:<sha>`. Only a verdict whose sha equals the current head counts, and
    the newest such comment decides, so a HOLD on an older head leaves the
    current head unreviewed (live). `None` when the comments cannot be read."""
    res = _gh(repo, "pr", "view", number, "--json", "comments,headRefOid",
              check=False)
    if res.returncode != 0:
        return None
    try:
        data = json.loads(res.stdout or "{}") or {}
        head = str(data.get("headRefOid") or "").lower()
        comments = data.get("comments")
        # An unreadable head is unknown (None), never "not held".
        if (re.fullmatch(r"[0-9a-f]{40}|[0-9a-f]{64}", head) is None
                or not isinstance(comments, list)):
            return None
        latest = None
        for c in comments:
            c = c or {}
            login = str((c.get("author") or {}).get("login") or "").lower()
            body = str(c.get("body") or "")
            if login not in _VERDICT_AUTHORS or not _SESSION_STAMP.search(body):
                continue
            lines = [ln for ln in body.splitlines() if ln.strip()]
            m = _VERDICT_LAST_LINE.match(lines[-1]) if lines else None
            if m and m.group(2).lower() == head:
                latest = m.group(1).upper()
    except (ValueError, AttributeError, TypeError):
        return None
    return latest == "HOLD"


def _bump_pr_liveness(repo: Path, number: str) -> tuple[str | None, str]:
    """Can the open bump PR still land without intervention? `(state, reason)`:

    `"draft"`       — an explicit release hold its owner must resolve.
    `"queued"`      — a merge group holds it; it may still land.
    `"progressing"` — never ejected from the merge queue, not held, and no
                      required check on its head has failed: its checks are
                      pending or green, so the steward will admit it.
    `"red"`         — it cannot land: a required check on its head failed (the
                      newest run concluded failure, cancelled, timed out, ...).
                      Reported ahead of an ejection or a missing arm, so a
                      caller can tell a red head from any other dead end.
    `"dead"`        — it cannot land: ejected from the merge queue, or its
                      head carries an explicit reviewer HOLD. `reason` says
                      which. An unarmed, unheld PR is `"progressing"`: the merge
                      steward admits approved green heads, nobody arms them.
    `None`          — unknown (query failed or the answer was incomplete);
                      never read as replaceable.

    A stale PR that is progressing or queued is safe to keep: when it lands,
    the push re-runs the drain, and `_undrained_units` assesses every merge
    that landed after it was cut. Closing it would only restart its checks.
    """
    res = _gh(repo, "api", "graphql", "-f", f"query={_LIVENESS_QUERY}",
              "-F", "owner={owner}", "-F", "name={repo}",
              "-F", f"number={number}", check=False)
    if res.returncode != 0:
        return None, "the bump PR state query failed"
    try:
        pr = (((json.loads(res.stdout or "{}") or {}).get("data") or {})
              .get("repository") or {}).get("pullRequest")
    except json.JSONDecodeError:
        return None, "the bump PR state query returned malformed JSON"
    if not isinstance(pr, dict) or pr.get("state") != "OPEN":
        return None, "the bump PR is not confirmed open"
    if pr.get("isDraft") is True:
        return "draft", "the bump PR is a draft"
    if pr.get("isInMergeQueue") is True:
        return "queued", "the bump PR is in the merge queue"
    if pr.get("isDraft") is not False or pr.get("isInMergeQueue") is not False:
        return None, "the bump PR draft/queue state is unknown"
    nodes = (pr.get("commits") or {}).get("nodes") or []
    rollup = ((nodes[0].get("commit") or {}).get("statusCheckRollup")
              if nodes and isinstance(nodes[0], dict) else None)
    contexts = (rollup or {}).get("contexts") or {}
    complete = (contexts.get("pageInfo") or {}).get("hasNextPage") is False
    failed = (_failed_required_check(contexts.get("nodes") or [])
              if rollup is not None and complete else None)
    if failed:
        return "red", f"on the bump PR {failed}"
    # Count the returned event nodes, never `totalCount`: GitHub's connection
    # `totalCount` ignores `itemTypes` and counts EVERY timeline item, so a PR
    # that was never queued would read as ejected. Each node's `__typename` is
    # checked so the answer cannot depend on how the filter is honoured.
    ejection_nodes = (pr.get("timelineItems") or {}).get("nodes")
    if not isinstance(ejection_nodes, list):
        return None, "the bump PR merge-queue history is unknown"
    if any(not isinstance(n, dict) or "__typename" not in n
           for n in ejection_nodes):
        return None, "the bump PR merge-queue history is unknown"
    if any(n["__typename"] == "RemovedFromMergeQueueEvent"
           for n in ejection_nodes):
        return "dead", "the bump PR was ejected from the merge queue"
    if pr.get("autoMergeRequest") is None:
        # Nobody arms PRs under the steward admission model: the steward
        # enqueues an approved, green head itself, and its sweep disarms any
        # arm. So an unarmed PR is waiting for review or admission and is live
        # unless its current head carries an explicit HOLD. An unreadable
        # comment list is never read as dead: recutting is the expensive action.
        if _head_hold(repo, number) is True:
            return "dead", "the bump PR carries a HOLD at its head"
    if rollup is None:
        # No check has reported on the head yet: the checks are still starting.
        return "progressing", "the bump PR checks have not reported yet"
    if not complete:
        return None, "the bump PR check list is incomplete"
    return "progressing", "the bump PR awaits review or admission with its required checks pending or green"


def _fetch_bump_tip(repo: Path, remote: str) -> str | None:
    """Fetch the bump branch and return its tip, or None when it is absent or
    cannot be fetched. The tip's objects must be local before any ancestry or
    file comparison against it."""
    fetched = _git(repo, "fetch", "--quiet", remote,
                   f"refs/heads/{BUMP_BRANCH}", check=False)
    if fetched.returncode != 0:
        return None
    tip = _git(repo, "rev-parse", "FETCH_HEAD", check=False).stdout.strip()
    return tip or None


def _marker_line(text: str) -> str | None:
    """The `Version-Bump-Applied:` trailer line of a commit message or PR body."""
    for line in text.splitlines():
        if line.startswith(f"{APPLIED_MARKER}:"):
            return line.strip()
    return None


def _normalise_bump_body(text: str) -> str:
    """Use one representation when comparing or writing a PR description."""
    return text.strip() + "\n"


def _report_body_reconcile_failure(action: str, number: str, detail: str) -> None:
    """Make a PR-description failure visible to both Actions and the log."""
    detail = " ".join(detail.split()) or "no error detail"
    line = (f"version-at-land: could not {action} the body of bump PR "
            f"#{number}: {detail}")
    print(f"::error title=version-at-land::{line}")
    _write_step_summary(f"- {line}")
    sys.stderr.write(line + "\n")


def _set_bump_pr_body(repo: Path, number: str, body: str) -> bool:
    """Replace the bump PR's description through the REST pulls endpoint.

    `gh pr edit` fails for the release bot's token in the workflow, so the
    description is written with a plain PATCH. A failure is reported with the
    API's own message; the next drain retries it through
    `_reconcile_bump_pr_body`."""
    res = _gh(repo, "api", "--method", "PATCH",
              f"repos/{{owner}}/{{repo}}/pulls/{number}",
              "-f", f"body={body}", check=False)
    if res.returncode != 0:
        detail = (res.stderr or res.stdout or "").strip()
        _report_body_reconcile_failure(
            "refresh", number, f"exit {res.returncode}: {detail}")
        return False
    return True


def _reconcile_bump_pr_body(repo: Path, number: str, tip: str) -> bool:
    """Make the standing bump PR's description describe its current head.

    Reviewers read the assigned versions from the description, so one that
    names an older drain range holds a correct head. The head commit's message
    is the description whenever their `Version-Bump-Applied` markers differ."""
    want = _git(repo, "log", "-1", "--format=%B", tip, check=False).stdout
    marker = _marker_line(want)
    if marker is None:
        return True
    got = _gh(repo, "api", f"repos/{{owner}}/{{repo}}/pulls/{number}",
              "--jq", ".body", check=False)
    if got.returncode != 0:
        detail = (got.stderr or got.stdout or "").strip()
        _report_body_reconcile_failure(
            "read", number, f"exit {got.returncode}: {detail}")
        return False
    if _normalise_bump_body(got.stdout) == _normalise_bump_body(want):
        return True
    return _set_bump_pr_body(repo, number, _normalise_bump_body(want))


def _tip_age_minutes(repo: Path, tip: str, now: int) -> int | None:
    """Minutes since the standing bump commit was built; None when unreadable."""
    stamp = _git(repo, "log", "-1", "--format=%ct", tip, check=False).stdout.strip()
    if not stamp.isdigit():
        return None
    return max(0, (now - int(stamp)) // 60)


def _plan_rises_above_tip(repo: Path, config: Config, plan: list[Assignment],
                          tip: str) -> bool:
    """Whether any surface needs a higher version than the standing bump carries.

    That is the one change worth an immediate update: the standing PR would
    otherwise land a number the range no longer justifies. An unreadable
    version at the tip counts as a rise, never as current."""
    surfaces = {s.name: s for s in config.surfaces}
    with _in_repo(repo):
        for a in plan:
            carried = _current_at_base(tip, surfaces[a.surface])
            if carried is None or _semver(a.assigned) > _semver(carried):
                return True
    return False


def _capability_assignment_is_stale(repo: Path, tip: str, head: str) -> bool:
    """Whether the standing bump assigns capability counters main has outgrown.

    `--assign-pending` assigns the capability material of the commit the bump
    was cut from. A landing that changes that material afterwards (a public
    header, a capability record) makes the assignment name a state main no
    longer has, and `agent_capability_manifest.py --check` rejects the merge
    result every time: the bump PR cannot land green until it is rebuilt on
    the new main. Unlike a version that merely lags, this is not something the
    next drain can absorb, so it is updated at once rather than held for the
    coalesce window. Unreadable history counts as stale: a rebuild is cheap
    and a doomed merge group is not."""
    cut = _git(repo, "rev-parse", "--verify", "--quiet", f"{tip}^1",
               check=False).stdout.strip()
    if not cut:
        return True
    carried = _git(repo, "diff", "--name-only", cut, tip, "--",
                   *CAPABILITY_RECORD_PATHS, check=False)
    if carried.returncode != 0:
        return True
    if not any(any(fnmatch.fnmatchcase(path, pattern)
                   for pattern in CAPABILITY_ASSIGNED_PATHS)
               for path in carried.stdout.split()):
        return False
    moved = _git(repo, "diff", "--quiet", cut, head, "--",
                 *CAPABILITY_RECORD_PATHS, check=False)
    return moved.returncode != 0


def _standing_bump_is_current(repo: Path, tip: str, head: str,
                              edited: list[str], message: str) -> bool:
    """Whether the bump just built on `head` is the bump the standing PR carries.

    True when the standing commit is a marker commit cut from an ancestor of
    `head`, changes exactly the files this build edited with identical content,
    and carries every trailer this build would. Merging it then releases the
    same versions, and the drain after its merge assesses the landings between
    its cut and its merge, so keeping it loses nothing. It also keeps a head a
    reviewer may already have approved instead of resetting the review on every
    landing that needs no new version."""
    body = _git(repo, "log", "-1", "--format=%B", tip, check=False).stdout
    if not any(line.startswith(f"{APPLIED_MARKER}:") for line in body.splitlines()):
        return False
    have = set(body.splitlines())
    if any(line not in have for line in message.splitlines()
           if line.startswith("Skill-Update:")):
        return False
    cut = _git(repo, "rev-parse", "--verify", "--quiet", f"{tip}^1",
               check=False).stdout.strip()
    if not cut or _git(repo, "merge-base", "--is-ancestor", cut, head,
                       check=False).returncode != 0:
        return False
    changed = set(_git(repo, "diff", "--name-only", f"{tip}^1", tip,
                       check=False).stdout.split())
    if changed != set(edited):
        return False
    for path in edited:
        ours = _git(repo, "rev-parse", f"HEAD:{path}", check=False).stdout.strip()
        theirs = _git(repo, "rev-parse", f"{tip}:{path}", check=False).stdout.strip()
        if not ours or ours != theirs:
            return False
    return True


def _list_open_bump_pr(repo: Path) -> tuple[bool, str | None]:
    """`(ok, number)` for the open PR on `BUMP_BRANCH`.

      ok=True,  number="N"  — a confirmed open bump PR.
      ok=True,  number=None — confirmed NO open bump PR.
      ok=False, number=None — the query FAILED (unknown state).

    The tri-state is load-bearing: a force-reclaim must never run on an UNKNOWN
    PR state (an API error must not be read as "no PR" and clobber a queued
    PR)."""
    remote_url = _git(repo, "remote", "get-url", "origin",
                      check=False).stdout.strip()
    match = re.search(r"github\.com[:/]([^/]+)/", remote_url)
    owner = match.group(1) if match else None
    # `gh pr list --head` accepts a branch name, not the REST-style
    # `<owner>:<branch>` spelling. Query the branch and enforce ownership from
    # the returned headRepositoryOwner field so a fork cannot become the
    # standing PR.
    res = _gh(repo, "pr", "list", "--head", BUMP_BRANCH, "--state", "open",
              "--json", "number,headRepositoryOwner", check=False)
    if res.returncode != 0:
        return False, None
    try:
        prs = json.loads(res.stdout or "[]")
    except json.JSONDecodeError:
        return False, None
    for pr in prs:
        if owner:
            head_owner = ((pr.get("headRepositoryOwner") or {}).get("login")
                          if isinstance(pr, dict) else None)
            if not head_owner or head_owner.lower() != owner.lower():
                continue
        if isinstance(pr, dict) and "number" in pr:
            return True, str(pr["number"])
    return True, None


def _remote_sha(repo: Path, remote: str, ref: str) -> str | None:
    """The SHA `remote` currently has for `ref`, or None if absent/unresolved.
    Used as the EXPLICIT `--force-with-lease` expectation so a reclaim is a real
    compare-and-swap against the exact state we decided was abandoned."""
    res = _git(repo, "ls-remote", remote, ref, check=False)
    if res.returncode != 0 or not res.stdout.strip():
        return None
    return res.stdout.split()[0].strip()


def _is_non_ff_rejection(detail: str) -> bool:
    """True ONLY for a genuine non-fast-forward rejection (the branch diverged)
    — the one case a reclaim is even considered. Match the NFF-specific signals
    (`non-fast-forward` / `fetch first`), NOT the generic `failed to push some
    refs` or a bare `[rejected]`: a pre-receive-hook / ruleset / `[remote
    rejected]` failure also emits those, and must fail loudly instead of
    entering the reclaim path."""
    d = detail.lower()
    return "non-fast-forward" in d or "fetch first" in d


def _arm_auto_merge(repo: Path, ref: str,
                    report: dict[str, str] | None = None) -> bool:
    """Confirm the bump PR is ready for the merge steward to admit. Despite the
    name it no longer arms auto-merge (see the comment at the end). A confirmed
    non-draft PR returns True. Drafts fail closed:
    they are an explicit release hold and must be closed or made ready by their
    owner before a replacement may be generated. Returns success."""
    draft = _gh(repo, "pr", "view", ref, "--json", "isDraft",
                "--jq", ".isDraft", check=False)
    if draft.returncode != 0:
        sys.stderr.write(f"version-at-land: cannot verify draft state for {ref}; "
                         "refusing to arm auto-merge.\n")
        return False
    if draft.stdout.strip() == "true":
        if report is not None:
            report["reason"] = "the bump PR is a draft"
        sys.stderr.write(f"version-at-land: bump PR {ref} is draft; preserving "
                         "the explicit hold and refusing to arm it.\n")
        return False
    if draft.stdout.strip() != "false":
        sys.stderr.write(f"version-at-land: unknown draft state for {ref}; "
                         "refusing to arm auto-merge.\n")
        return False
    # Deliberately no `gh pr merge --auto`: the merge steward is the only
    # admission writer. It enqueues an approved, green head itself, and its
    # stale-arm sweep disarms any arm made here and labels the PR unmanaged.
    return True


def _commit_bump(repo: Path, message: str, now: int) -> str:
    """Commit the staged bump dated `now` and return the new commit's SHA.

    The date comes from the caller's clock, not the process clock, so the same
    inputs always build the same commit: a rebuild that changes nothing yields
    the standing head's SHA (and is then recognised as such), and the commit
    time the window is measured from is the time the run was told it is."""
    env = dict(os.environ)
    env["GIT_AUTHOR_DATE"] = env["GIT_COMMITTER_DATE"] = f"{now} +0000"
    subprocess.run(["git", "-C", str(repo), "commit", "--no-verify", "-m", message],
                   check=True, capture_output=True, text=True, encoding="utf-8",
                   env=env)
    return _rev_parse(repo, "HEAD")


def _update_standing_pr(
    repo: Path, config: Config, *, remote: str, number: str, tip: str,
    plan: list[Assignment], base: str, head: str, state: str | None,
    window: int, release_now: bool, now: int, report: dict[str, str] | None,
) -> str:
    """Bring the standing bump PR's branch up to the bump built on `head`.

    Returns `"pr-updated"` after replacing the branch head (one compare-and-swap
    push against the observed `tip`; the PR, its number, labels and review
    thread stay), `"stale-wait"` when the standing head already is this bump
    and is healthy, `"standing-held"` when an update is due but the coalesce
    window has not passed, no surface needs a higher version and the head's
    capability assignment still matches main, `"noop"` when
    the plan writes nothing, and `"exhausted"` when the push lost its lease.

    A dead or red head is repaired the same way: replacing the head clears the
    reviewer verdict and reruns the checks, which is all a recut did, without
    closing the PR. The window bounds that repair too, so a persistently red
    head is retried once per window, not on every drain."""
    edited = _write_plan(repo, config, plan)
    if not edited:
        return "noop"
    _validate_writer_paths(config, edited, repo)
    message = _bump_message(plan, base, head, edited)
    _git(repo, "add", "--", *dict.fromkeys(edited))
    built = _commit_bump(repo, message, now)
    if built == tip:
        # The rebuild is the standing head byte for byte: pushing it would
        # change nothing, so it is not an update.
        return "stale-wait"

    current = _standing_bump_is_current(repo, tip, head, edited, message)
    if current and state == "progressing":
        return "stale-wait"
    age = _tip_age_minutes(repo, tip, now)
    rises = (not current) and _plan_rises_above_tip(repo, config, plan, tip)
    doomed = (not current) and _capability_assignment_is_stale(repo, tip, head)
    if not (release_now or window <= 0 or rises or doomed or age is None
            or age >= window):
        if report is not None:
            report.update(coalesce=(
                f"the standing bump PR was built {age} min ago (window "
                f"{window} min) and no surface needs a higher version"))
        return "standing-held"

    pushed = _git(repo, "push", "--porcelain",
                  f"--force-with-lease=refs/heads/{BUMP_BRANCH}:{tip}",
                  remote, f"HEAD:refs/heads/{BUMP_BRANCH}", check=False)
    if pushed.returncode != 0:
        sys.stderr.write(
            f"version-at-land: updating {BUMP_BRANCH} was rejected (exit "
            f"{pushed.returncode}); the branch moved under us.\n"
            f"{(pushed.stderr or pushed.stdout or '').strip()}\n")
        return "exhausted"
    if not _set_bump_pr_body(repo, number, message):
        return "body-reconcile-failed"
    return "pr-updated"


def _drive_standing_pr(
    repo: Path, config: Config, *, remote: str, number: str, tip: str | None,
    plan: list[Assignment], base: str, head: str, heal_stale: bool,
    window: int, release_now: bool, now: int, report: dict[str, str] | None,
) -> str:
    """Decide what this drain does to the one standing bump PR; see
    `apply_via_pr` for the statuses."""
    covers = _bump_pr_covers(repo, number, head)
    if covers is True and not heal_stale:
        return ("pending" if _arm_auto_merge(repo, number, report)
                else "arm-failed")
    state, reason = _bump_pr_liveness(repo, number)
    if report is not None:
        report.update(pr=number, reason=reason)
    if covers is True and state != "red":
        return ("pending" if _arm_auto_merge(repo, number, report)
                else "arm-failed")
    if covers is None or state not in ("progressing", "red", "dead",
                                       "queued"):
        # Unknown coverage or state, or a draft: an explicit hold or a
        # fact that could not be read is never replaced.
        return "stale-defer"
    if state == "queued":
        return "stale-wait"
    if state in ("red", "dead") and not heal_stale and not (
            tip is not None and _capability_assignment_is_stale(repo, tip, head)):
        # A head whose capability assignment main has outgrown can never
        # land, so repairing it needs no opt-in.
        return "stale-defer"
    if tip is None:
        # The branch could not be read, so there is nothing to compare
        # with or replace; wait rather than guess.
        return ("stale-wait" if state == "progressing"
                else "stale-defer")
    return _update_standing_pr(
        repo, config, remote=remote, number=number, tip=tip, plan=plan,
        base=base, head=head, state=state, window=window,
        release_now=release_now, now=now, report=report)


def apply_via_pr(
    repo: Path,
    config: Config,
    remote: str = "origin",
    branch: str = "main",
    fallback_base: str | None = None,
    heal_stale: bool = False,
    report: dict[str, str] | None = None,
    coalesce_window: int = 0,
    release_now: bool = False,
    release_spacing: int = 0,
    queue_reader: Callable[[Path, str], int | None] | None = None,
    landing_reader: Callable[[Path, Config, str], int | None] | None = None,
    spacing_reader=None,
    now: int | None = None,
) -> tuple[str, list[Assignment]]:
    """PR-route bumper: keep ONE standing `chore: bump versions` PR on
    `BUMP_BRANCH`. With none open, build the bump and open it; with one open,
    update it in place (see "pr-updated") instead of opening or recutting a
    second. The merge steward admits it; nothing here arms it. Returns
    `(status, plan)`:

      "noop"       — nothing to assign (no intent, or every surface already at/
                     above target at the fresh head).
      "held"       — only plugin patch intent is pending and no bump PR is open;
                     it stays pending until another surface or a higher plugin
                     level needs a bump, it is 24 hours old, or it predates the
                     latest 06:00 UTC (see `plugin_patch_drain_due`).
                     `release_now` bypasses the hold.
      "pending"    — an open bump PR already exists; this run RE-ARMS its
                     auto-merge (healing a prior failed arm) and defers instead
                     of opening a rival PR.
      "pr-opened"  — a bump PR was pushed, opened, and armed.
      "arm-failed" — the PR is open but auto-merge could not be armed; the run
                     fails (visible + retried) and the next drain re-arms it via
                     the "pending" path, so there is no permanent wedge.
      "pr-updated" — the standing bump PR was cut before this merge and is now
                     replaced in place by the bump built on the current main
                     (one compare-and-swap push; the PR stays). This is also
                     how a dead or red head is repaired with `heal_stale`:
                     replacing it clears the verdict and reruns the checks.
      "body-reconcile-failed" — the standing PR branch was left in place, but
                     its description could not be read or refreshed; the run
                     fails so the next drain retries the reconciliation.
      "standing-held" — an update is due but `coalesce_window` has not passed
                     since the standing head was built, no surface needs a
                     higher version, and no capability landing has outgrown
                     the head's counter assignment; the PR keeps its head. `report` carries
                     the reason.
      "stale-wait" — the standing bump PR is left as it is: it is in the merge
                     queue, its head already is the bump this run would build,
                     or its branch could not be read. Its landing re-runs the
                     drain, which bumps every merge after its cut point.
      "stale-defer" — the standing bump PR cannot be moved past: a draft hold,
                     an unknown state, or a dead end (ejected from the merge
                     queue, held, or a required check failed) with the heal
                     off. The run fails.
      "spaced"     — no bump PR is open, but `spacing_decision` holds a new
                     one: the last VERIFIED release-bot bump landed under
                     `release_spacing` minutes ago, the release can still
                     publish, or main moved while this drain ran (the push that moved it re-runs the drain). The
                     run is green; a later drain opens the PR once the spacing
                     has passed, and it covers every merge since the last
                     marker. Only `release_now` bypasses it (a due plugin patch
                     does not). `release_spacing` 0 (the default) never holds.
      "spacing-unverified" — spacing is on and the drain would open a new
                     bump PR, but the open-PR lookup failed or no verified
                     release-bot bump landing or release evidence could be read. It holds (fails
                     closed) and the run fails, so the gap is visible.
      "coalesced"  — no bump PR is open, but `coalesce_decision` holds a new
                     one: other PRs are waiting in the merge queue and the last
                     bump landed under `coalesce_window` minutes ago. The run is
                     green; a later push or the scheduled drain opens the PR,
                     and it covers every merge since the last marker. `report`
                     carries the reason. `coalesce_window` 0 (the default)
                     never holds.

    Safety:
      * Regression — `_strictly_increasing` drops any assignment not exceeding
        the fresh-head version (fail-closed if that version is unreadable), so a
        stale / racing drain never writes a number <= what already landed.
      * Concurrency — the workflow SERIALIZES all PR-route drains (a single
        constant `concurrency` group when PULP_BUMP_ROUTE=pr), so no two drains
        run at once and the reclaim has no competitor. The in-function guards
        are defense-in-depth for that invariant: plain (non-force) push first
        (never clobbers); a divergent branch is reclaimed ONLY on a CONFIRMED
        "no open PR" (an errored/unknown lookup fails closed), and even then via
        an EXPLICIT `--force-with-lease=<branch>:<observed-sha>` compare-and-swap.
        A live queued PR's head is never overwritten.
      * No arm — the PR is never armed here: the merge steward is the only
        admission writer. A draft (explicit hold) still returns "arm-failed"
        (red, retried), never a green defer.
      * Double-bump — independent of marker survival: a re-drained landed range
        yields an empty `_strictly_increasing` plan → noop.
    """
    # Rejects a negative or non-integer spacing before anything is fetched.
    parse_spacing_minutes(release_spacing, "release_spacing")
    _git(repo, "fetch", "--quiet", remote, branch)
    head = _rev_parse(repo, f"{remote}/{branch}")
    _git(repo, "reset", "--hard", head)

    base = drain_base(repo, head, fallback_base)
    with _in_repo(repo):
        plan = plan_for_range(repo, config, base, head)
    plan = _strictly_increasing(repo, config, plan, head)
    if not plan:
        return "noop", []

    # One open bump PR at a time (the debounce lock). If one exists, RE-ARM its
    # auto-merge (heals a prior failed arm) and defer rather than opening a rival.
    # A failed re-arm surfaces as "arm-failed" (red run) — never a green defer,
    # or a persistently-unarmable PR would wedge the drain silently.
    ok, existing = _list_open_bump_pr(repo)
    # Plugin patch numbers only signal a marketplace update, so with a
    # CONFIRMED absence of a bump PR they wait for another surface's bump, a
    # higher plugin level, or the drain decision. An open or unknown bump PR is
    # always handled below. A release that is due also skips new-PR coalescing,
    # or a queued PR could push it past the day it was meant to ship.
    plugin_release_due = False
    if ok and existing is None and is_plugin_only_patch(plan):
        plugin_release_due = release_now or plugin_patch_drain_due(
            oldest_intent_epoch(repo, config, base, head),
            now if now is not None else int(time.time()))
        if not plugin_release_due:
            if report is not None:
                report["hold"] = PLUGIN_PATCH_HOLD_MESSAGE
            return "held", plan
    if release_spacing > 0 and not release_now and (not ok or existing is None):
        # Every landed bump is a tagged release build on the shared Macs, so a
        # new bump PR waits out the spacing even on an empty merge queue. A due
        # plugin patch waits too; only an explicit `release_now` skips it. The
        # gate fails closed: an unknown PR state or an unverifiable landing
        # holds the bump instead of opening it.
        if not ok:
            if report is not None:
                report.update(spacing=(
                    "the open bump PR lookup failed, so the drain cannot tell "
                    "whether a new bump PR is due"))
            return "spacing-unverified", plan
        # The fetch above came before the lookup. If a standing bump landed in
        # between, the lookup reads "none open" while `head` still predates
        # that landing, so the spacing would be measured from the bump before
        # it. Read main again and hold if it moved: the push that moved it
        # re-runs the drain against the new head.
        _git(repo, "fetch", "--quiet", remote, branch)
        fresh = _rev_parse(repo, f"{remote}/{branch}")
        if fresh != head:
            if report is not None:
                report.update(spacing=(
                    f"main moved from {head[:12]} to {fresh[:12]} while the "
                    "drain ran; the drain that push started decides"))
            return "spaced", plan
        stamp = now if now is not None else int(time.time())
        landed = (landing_reader or verified_last_bump_landing)(repo, config, head)
        eligible, state = (spacing_reader or release_spacing_epoch)(
            repo, config, head, landed, release_spacing)
        if eligible is None:
            if report is not None:
                report["spacing"] = ("the release is still running or retryable"
                                     if state == "pending" else state)
            return ("spaced" if state == "pending" else "spacing-unverified"), plan
        minutes = max(0, (stamp - landed) // 60)
        hold, why = spacing_decision(
            minutes_since_last_bump=minutes,
            spacing_minutes=release_spacing, release_now=release_now)
        if state == "failed":
            hold = stamp < eligible
            why = "failed release; next bump eligible at " + str(eligible)
        if report is not None:
            report.update(spacing=why)
        if hold:
            return ("spacing-unverified" if minutes is None else "spaced"), plan
    if ok and existing is None and coalesce_window > 0:
        # Only a CONFIRMED absence of a bump PR is held; an open PR keeps its
        # re-arm / wait / heal handling below, and an unknown lookup opens as
        # before.
        stamp = now if now is not None else int(time.time())
        hold, why = coalesce_decision(
            other_queue_entries=(queue_reader or _other_merge_queue_entries)(repo, branch),
            minutes_since_last_bump=_minutes_since_last_bump(repo, head, stamp),
            window_minutes=coalesce_window,
            release_now=release_now or plugin_release_due)
        if report is not None:
            report.update(coalesce=why)
        if hold:
            return "coalesced", plan
    if ok and existing is not None:
        # The one standing bump PR. A bump PR whose branch contains `head`
        # carries this merge's intent. One cut before `head` is brought up to
        # `head` in place: the bump is cumulative from the last marker, so
        # replacing its head loses nothing and no second PR is ever opened. An
        # update waits while the PR is in the merge queue (a push would eject
        # it; its landing re-runs the drain, which bumps every merge after its
        # cut point), and is spaced by the coalesce window unless a surface
        # needs a higher version. Unknown coverage is treated as NOT covering.
        stamp = now if now is not None else int(time.time())
        tip = _fetch_bump_tip(repo, remote)
        status_report = report if report is not None else {}
        status = _drive_standing_pr(
            repo, config, remote=remote, number=existing, tip=tip, plan=plan,
            base=base, head=head, heal_stale=heal_stale,
            window=coalesce_window, release_now=release_now, now=stamp,
            report=status_report)
        draft_hold = (status in ("stale-defer", "arm-failed")
                      and status_report.get("reason") == "the bump PR is a draft")
        if (status not in ("pr-updated", "exhausted", "body-reconcile-failed")
                and tip is not None and not draft_hold):
            # An update writes its own description, and a lost push means the
            # head is no longer `tip`. Every other outcome keeps the head, so
            # a description an earlier drain failed to refresh is repaired
            # here.
            if not _reconcile_bump_pr_body(repo, existing, tip):
                status = "body-reconcile-failed"
        return status, plan

    edited = _write_plan(repo, config, plan)
    if not edited:
        return "noop", plan
    _validate_writer_paths(config, edited, repo)

    # Stage ONLY the edited version files (never `git add -A` — a blanket add
    # re-stages this repo's submodule gitlink).
    _git(repo, "add", "--", *dict.fromkeys(edited))
    _commit_bump(repo, _bump_message(plan, base, head, edited),
                 now if now is not None else int(time.time()))

    # Plain push first — creates the branch or fast-forwards it. A NON-force
    # push cannot clobber anyone.
    pushed = _git(repo, "push", "--porcelain",
                  remote, f"HEAD:{BUMP_BRANCH}", check=False)
    if pushed.returncode != 0:
        # Combine both streams — porcelain writes the ref status to stdout while
        # the "Updates were rejected" hint goes to stderr.
        detail = f"{pushed.stderr or ''}\n{pushed.stdout or ''}".strip()
        # Only a non-fast-forward rejection means the branch diverged. Auth /
        # hook / ruleset / network failures are NOT concurrent-drain losses.
        if not _is_non_ff_rejection(detail):
            sys.stderr.write(f"version-at-land: push to {BUMP_BRANCH} failed — "
                             f"not a fast-forward rejection (exit "
                             f"{pushed.returncode}).\n{detail}\n")
            return "exhausted", plan
        # Divergent branch. Capture the EXACT current remote SHA NOW, before the
        # PR check, so the reclaim lease is a compare-and-swap against precisely
        # this state — a competitor that pushes afterward moves the ref and the
        # explicit lease rejects (an implicit lease would be defeated by a fetch
        # adopting the competitor's head; see git-push docs).
        observed = _remote_sha(repo, remote, BUMP_BRANCH)
        ok, other = _list_open_bump_pr(repo)
        if not ok:
            # UNKNOWN PR state — never force over a possibly-queued PR head.
            sys.stderr.write("version-at-land: cannot confirm bump-PR state; "
                             "refusing to reclaim the branch.\n")
            return "exhausted", plan
        if other is not None:
            # A live queued PR owns the branch — re-arm it, never clobber.
            return ("pending" if _arm_auto_merge(repo, other)
                    else "arm-failed"), plan
        if observed is None:
            sys.stderr.write(f"version-at-land: {BUMP_BRANCH} diverged but its "
                             "SHA could not be read; refusing to reclaim.\n")
            return "exhausted", plan
        # Confirmed no PR → stale abandoned branch. Reclaim with an EXPLICIT
        # lease at the observed SHA (a true CAS, not the fetch-defeatable
        # implicit form).
        reclaimed = _git(repo, "push",
                         f"--force-with-lease={BUMP_BRANCH}:{observed}",
                         "--porcelain", remote, f"HEAD:{BUMP_BRANCH}", check=False)
        if reclaimed.returncode != 0:
            rdetail = (reclaimed.stderr or reclaimed.stdout or "").strip()
            sys.stderr.write(f"version-at-land: reclaim of {BUMP_BRANCH} rejected "
                             f"(exit {reclaimed.returncode}) — the branch moved "
                             f"under us; a concurrent drain won.\n{rdetail}\n")
            ok2, other2 = _list_open_bump_pr(repo)
            if ok2 and other2 is not None:
                return ("pending" if _arm_auto_merge(repo, other2)
                        else "arm-failed"), plan
            return "exhausted", plan

    created = _gh(repo, "pr", "create", "--base", branch, "--head", BUMP_BRANCH,
                  "--title", BUMP_SUBJECT,
                  "--label", "automation",
                  "--body", _bump_message(plan, base, head), check=False)
    if created.returncode != 0:
        stderr = created.stderr or ""
        # A concurrent drain opened the PR between our checks — GitHub rejects a
        # second open PR from the same head. Re-arm theirs and defer; a failed
        # re-arm surfaces as "arm-failed", never a green defer.
        if "already exists" in stderr or "a pull request for branch" in stderr:
            ok, other = _list_open_bump_pr(repo)
            if ok and other is not None:
                return ("pending" if _arm_auto_merge(repo, other)
                        else "arm-failed"), plan
            # `create` says a PR exists but the lookup errored or found none —
            # an inconsistent/unknown state. Fail closed (red), do NOT report a
            # green "pending" for a PR we could not confirm or arm.
            sys.stderr.write("version-at-land: pr create reported an existing PR "
                             "but it could not be confirmed/armed.\n")
            return "exhausted", plan
        sys.stderr.write(f"version-at-land: pr create failed "
                         f"(exit {created.returncode}).\n{stderr}\n")
        return "exhausted", plan

    if not _arm_auto_merge(repo, BUMP_BRANCH):
        # PR is open but unarmed — fail loudly so the run is red + retried; the
        # next drain re-arms it via the "pending" path (no permanent wedge).
        return "arm-failed", plan
    return "pr-opened", plan


# ── CLI ──────────────────────────────────────────────────────────────────────

def _write_step_summary(line: str) -> None:
    """Append `line` to the Actions job summary when running in a job."""
    path = os.environ.get("GITHUB_STEP_SUMMARY")
    if not path:
        return
    try:
        with open(path, "a", encoding="utf-8") as fh:
            fh.write(f"{line}\n")
    except OSError:
        pass


def _write_assignment_summary(status: str, plan: list[Assignment]) -> None:
    """Record one compact, machine-readable release-writer outcome."""
    _write_step_summary("### version-at-land")
    _write_step_summary(f"- status: `{status}`")
    if plan:
        assignments = ", ".join(
            f"`{a.surface}` {a.current} -> {a.assigned} ({a.level})"
            for a in plan)
        _write_step_summary(f"- assignments: {assignments}")
    else:
        _write_step_summary("- assignments: none")


def _repo_root() -> Path:
    return Path(subprocess.run(["git", "rev-parse", "--show-toplevel"],
                               check=True, capture_output=True, text=True, encoding="utf-8").stdout.strip())


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base",
                    help="Start of the drain range (exclusive). Required in "
                         "--mode dry-run/apply. In --push it is only a FALLBACK "
                         "base (e.g. a push event's `before` SHA) used when the "
                         "bot has never run and no Version-Bump-Applied marker "
                         "exists yet; the marker takes precedence otherwise.")
    ap.add_argument("--head", default="HEAD", help="End of the range (default: HEAD).")
    ap.add_argument("--config", default="tools/scripts/versioning.json")
    ap.add_argument("--mode", choices=["dry-run", "apply"], default="dry-run",
                    help="dry-run (default): print, write nothing. apply: write "
                         "version files in place (caller commits).")
    ap.add_argument("--push", action="store_true",
                    help="Hardened single-writer transaction: recompute from a "
                         "fresh origin, write + commit with a Version-Bump-Applied "
                         "marker, and push --ff-only with retry. Ignores --base/"
                         "--head/--mode (derives the range from the remote).")
    ap.add_argument("--route", choices=["direct", "pr"], default="direct",
                    help="With --push, how the bump lands. 'direct' (default): "
                         "push --ff-only straight to the branch — today's "
                         "behavior, incompatible with a 'Require merge queue' "
                         "rule. 'pr': open a bump PR on a dedicated branch and "
                         "leave it for the merge steward to admit through the merge "
                         "queue. The workflow selects this via the "
                         "PULP_BUMP_ROUTE repo variable; unset ⇒ direct ⇒ no "
                         "behavior change.")
    ap.add_argument("--heal-stale-pr", action="store_true",
                    help="With --route pr: repair the standing bump PR when it is "
                         "a dead end (ejected from the merge queue, held at "
                         "its head, or a required check failed) by replacing "
                         "its head in place, which clears the verdict and "
                         "reruns the checks. Never closes or reopens the PR. "
                         "Without it a dead standing PR fails the run "
                         "(stale-defer). The workflow enables this via the "
                         "PULP_BUMP_HEAL_STALE_PR repo variable.")
    ap.add_argument("--coalesce-minutes", type=int,
                    default=int(os.environ.get("PULP_BUMP_COALESCE_MINUTES",
                                               COALESCE_WINDOW_MINUTES)),
                    help="With --route pr: hold a new bump PR while other PRs "
                         "are in the merge queue, for up to this many minutes "
                         "after the last bump landed, and update the standing "
                         "bump PR no more often than this unless a surface "
                         "needs a higher version (0 disables). Default "
                         "PULP_BUMP_COALESCE_MINUTES or "
                         f"{COALESCE_WINDOW_MINUTES}.")
    # argparse applies `type` to a string default too, so a bad value from the
    # environment is rejected exactly like one on the command line (exit 2).
    ap.add_argument("--release-spacing-minutes", type=_spacing_arg,
                    default=os.environ.get(SPACING_ENV,
                                           str(RELEASE_MIN_SPACING_MINUTES)),
                    help="With --route pr: open no new bump PR (and so cut no "
                         "release) until this many minutes after the last bump "
                         "landed, even on an empty merge queue (0 disables). "
                         "Only --release-now bypasses it. Default "
                         "PULP_RELEASE_MIN_SPACING_MINUTES or "
                         f"{RELEASE_MIN_SPACING_MINUTES}.")
    ap.add_argument("--release-now", action="store_true",
                    default=os.environ.get("PULP_BUMP_RELEASE_NOW", "") == "true",
                    help="With --route pr: open the bump PR now, ignoring "
                         "coalescing, because a release needs the number. "
                         "Also PULP_BUMP_RELEASE_NOW=true.")
    ap.add_argument("--remote", default="origin")
    ap.add_argument("--branch", default="main")
    ap.add_argument("--max-retries", type=int, default=3)
    ap.add_argument("--json", action="store_true", help="Emit the plan as JSON.")
    args = ap.parse_args(argv)

    repo = _repo_root()
    config_path = Path(args.config)
    if not config_path.is_absolute():
        config_path = repo / config_path
    config = load_config(config_path)

    if args.push:
        report: dict[str, str] = {}
        if args.route == "pr":
            status, plan = apply_via_pr(
                repo, config, remote=args.remote, branch=args.branch,
                fallback_base=args.base, heal_stale=args.heal_stale_pr,
                report=report, coalesce_window=args.coalesce_minutes,
                release_now=args.release_now,
                release_spacing=args.release_spacing_minutes,
            )
        else:
            status, plan = apply_and_push(
                repo, config, remote=args.remote, branch=args.branch,
                max_retries=args.max_retries, fallback_base=args.base,
            )
        if args.json:
            print(json.dumps({"status": status,
                              "plan": [a.__dict__ for a in plan]}, indent=2))
        elif status == "noop":
            print("version-at-land: no version intent in range — nothing to push.")
        elif status == "pending":
            print("version-at-land: a bump PR is already open — deferring to it.")
        elif status == "held":
            line = f"version-at-land: {report.get('hold', PLUGIN_PATCH_HOLD_MESSAGE)}"
            print(line)
            _write_step_summary(line)
        elif status in ("applied", "pr-opened"):
            verb = "pushed" if status == "applied" else "opened bump PR for"
            for a in plan:
                print(f"version-at-land: {a.surface} {verb} {a.current} -> "
                      f"{a.assigned} ({a.level})")
        elif status == "pr-updated":
            for a in plan:
                print(f"version-at-land: updated bump PR #{report.get('pr')} in "
                      f"place: {a.surface} {a.current} -> {a.assigned} ({a.level})")
        elif status == "standing-held":
            line = (f"version-at-land: bump PR #{report.get('pr')} keeps its "
                    f"head: {report.get('coalesce')}.")
            print(f"::notice title=version-at-land::{line}")
            _write_step_summary(line)
        elif status == "stale-wait":
            # A routine wait, not a failure: the retry is the push that lands
            # the open bump PR, and the PR's dequeue or a failed required check
            # re-runs this drain if it becomes a dead end instead.
            line = (f"version-at-land: leaving bump PR #{report.get('pr')} as it "
                    f"is ({report.get('reason')}). Its landing re-runs the "
                    "drain, which bumps the rest.")
            print(f"::notice title=version-at-land::{line}")
            _write_step_summary(line)
        elif status == "spaced":
            # A deliberate hold, not a failure: a later drain opens the bump PR
            # once the spacing has passed, and it covers this merge too.
            line = ("version-at-land: holding the bump PR to space releases: "
                    f"{report.get('spacing')}.")
            print(f"::notice title=version-at-land::{line}")
            _write_step_summary(line)
        elif status == "spacing-unverified":
            sys.stderr.write(
                "version-at-land: holding the bump PR because release spacing "
                f"could not be verified: {report.get('spacing')}. The drain "
                "fails closed; it retries on the next run.\n")
            return 1
        elif status == "coalesced":
            # A deliberate hold, not a failure: the bump PR opens on a later
            # push or scheduled drain and covers this merge too.
            line = ("version-at-land: holding the bump PR to coalesce merges: "
                    f"{report.get('coalesce')}.")
            print(f"::notice title=version-at-land::{line}")
            _write_step_summary(line)
        elif status == "stale-defer":
            pr = report.get("pr")
            why = report.get("reason")
            detail = (f" Bump PR #{pr}: {why}." if pr and why else "")
            sys.stderr.write(
                "version-at-land: the open bump PR was cut BEFORE this merge and "
                f"the drain cannot move past it.{detail} A draft is a release "
                "hold its owner must resolve; an unknown state is retried; a "
                "dead end is repaired in place with "
                "PULP_BUMP_HEAL_STALE_PR=true.\n")
            return 1
        elif status == "arm-failed":
            sys.stderr.write(
                "version-at-land: bump PR opened but auto-merge could not be "
                "armed. Failing so it retries; the next drain re-arms it.\n")
            return 1
        elif status == "body-reconcile-failed":
            sys.stderr.write(
                "version-at-land: bump PR description could not be read or "
                "refreshed; the next drain will retry.\n")
            _write_assignment_summary(status, plan)
            return 1
        else:  # "exhausted"
            sys.stderr.write(
                "version-at-land: could not land the bump "
                f"(status={status}). See the error above. Re-run.\n")
            return 1
        _write_assignment_summary(status, plan)
        return 0

    if not args.base:
        ap.error("--base is required unless --push is given")

    # Derive the level from the live path + conventional-commit heuristic over
    # the drain range (not positive intent trailers), bumping FROM each
    # surface's version at `base`.
    plan = plan_for_range(repo, config, args.base, args.head)

    if args.mode == "apply":
        _write_plan(repo, config, plan)

    if args.json:
        print(json.dumps([a.__dict__ for a in plan], indent=2))
    elif not plan:
        print("version-at-land: no version intent in range — nothing to assign.")
    else:
        verb = "would assign" if args.mode == "dry-run" else "assigned"
        for a in plan:
            print(f"version-at-land: {a.surface} {verb} {a.current} -> {a.assigned} "
                  f"({a.level})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
