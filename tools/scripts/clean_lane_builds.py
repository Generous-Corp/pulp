#!/usr/bin/env python3
"""Reclaim build directories, marked artifact directories and finished lane clones.

Agent lanes live in plain clones under a root such as
`<worktrees>/lanes/<lane>/<clone>`. `git worktree` based reapers
(`clean_worktree_builds.sh`, `clean_build_cov.sh`) never see them, so each
finished lane leaves tens of gigabytes behind. This tool covers that case.

It is a DRY RUN by default: it lists what it would reclaim and prints a plan
id. `--yes --plan-id <id>` acts on exactly that plan. Per lane it considers:

  * build output directories at the top level of a checkout (`build`,
    `build-*`, `build_*`, `_build`, `.build`, `DerivedData`);
  * directories a person enrolled as disposable by putting a
    `.reaper-disposable` file in them (an extracted SDK copy, a package
    staging tree). Nothing else is ever guessed to be disposable: a directory
    that merely looks like an artifact is data;
  * whole lane directories that are finished.

A build or enrolled entry is reclaimable only when ALL of these hold:

  1. the checkout's HEAD is an ancestor of the remote default branch, or a
     pull request containing HEAD is merged or closed and none is open
     (`ghread` for Generous-Corp, `ghapp` for danielraffel);
  2. nothing in the checkout was modified in the last `--idle-hours` (48);
  3. no live process has a cwd or open file under the checkout;
  4. the tracked tree is clean;
  5. the entry holds no tracked file, no `.reaper-keep` marker, and no git
     repository or worktree metadata anywhere inside it;
  6. no `.reaper-keep` marker sits on the entry, its checkout, any wrapper
     directory above it, its lane or the root.

A whole lane is reclaimable only when every checkout in it has a head that
reached the default branch or a merged PR (a closed, unmerged PR frees builds
but never the lane), is clean (rule 4, with no untracked or git-ignored files
outside build and enrolled entries), owns no linked worktree, records no active
worktree lineage, and every local branch, tag and ref is durable: reachable from
a tip that `git ls-remote` reports now, or the head of a merged PR into the
default branch. Local remote-tracking refs are never trusted. The lane holds no
file or directory outside its checkouts and no `.reaper-keep` marker; it has
been idle for `--lane-idle-days` (7), nothing is open under it, and no git
repository other than the lane's checkouts hides anywhere inside it, including
inside the checkouts' own entries.

`--root` must be a directory named `lanes`, or hold a `.lane-reaper-root`
file, so a checkout directory is never mistaken for a lane root.

Any measurement that cannot be made (no `lsof`, an `lsof` that exits nonzero, a
failed API call, an unparseable remote, an unreachable remote) blocks
reclamation instead of passing it.

Acting: the plan id covers the root and, for every reclaimable target, its
path, device, inode and modification time, so any change since the dry run
refuses the whole pass. Before each removal the target is assessed again from
scratch (a fresh process listing, no cached PR answers), its identity must
match the plan, it is renamed to a `.reaping-*` sibling that is recorded in a
journal at `<root>/.lane-reaper-journal.json` before the rename, the renamed
object is checked against the plan and the keep and idle gates once more
(a failure renames it back), and only then is that renamed path deleted. A
`.reaping-*` name that the journal does not vouch for (same path, same inode)
is ordinary data and is never touched; a journaled one left by an interrupted
deletion is finished on the next run.

Usage:
    clean_lane_builds.py --root /path/to/lanes                       # dry run, prints a plan id
    clean_lane_builds.py --root /path/to/lanes --yes --plan-id <id>  # act on that plan
"""

from __future__ import annotations

import argparse
import bisect
import fcntl
import fnmatch
import hashlib
import json
import math
import os
import re
import shutil
import stat
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

DEFAULT_IDLE_HOURS = 48.0
DEFAULT_LANE_IDLE_DAYS = 7.0
DEFAULT_CACHE_TTL_HOURS = 6.0
KEEP_MARKER = ".reaper-keep"
DISPOSABLE_MARKER = ".reaper-disposable"
ROOT_NAME = "lanes"
ROOT_MARKER = ".lane-reaper-root"
REAPING_PREFIX = ".reaping-"
JOURNAL_NAME = ".lane-reaper-journal.json"
LOCK_NAME = ".lane-reaper.lock"
EXIT_REFUSED = 2
EXIT_INSTRUMENT_UNAVAILABLE = 3

BUILD_PATTERNS = ("build", "build-*", "build_*", "_build", ".build", "deriveddata")

PROVIDERS = {"generous-corp": "PULP_REAPER_GHREAD", "danielraffel": "PULP_REAPER_GHAPP"}
PROVIDER_DEFAULTS = {"PULP_REAPER_GHREAD": "ghread", "PULP_REAPER_GHAPP": "ghapp"}


class InstrumentUnavailable(RuntimeError):
    """A required measurement (lsof) cannot be trusted; nothing may be reaped."""


def git_env() -> dict[str, str]:
    env = dict(os.environ)
    # Reading status must not refresh the index: that would stamp every
    # checkout as recently modified and defeat the idle gate.
    env["GIT_OPTIONAL_LOCKS"] = "0"
    env["GIT_TERMINAL_PROMPT"] = "0"
    return env


def run(cmd: list[str], cwd: str | Path | None = None, timeout: float = 600) -> tuple[int, str]:
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                           timeout=timeout, env=git_env())
    except (OSError, subprocess.TimeoutExpired) as exc:
        return 127, str(exc)
    return p.returncode, p.stdout


def git(path: Path, *args: str, timeout: float = 600) -> tuple[int, str]:
    return run(["git", "-C", str(path), *args], timeout=timeout)


def ident(path: Path) -> tuple[int, int, int] | None:
    """(device, inode, mtime_ns) of the object itself, never of a link target."""
    try:
        st = os.lstat(path)
    except OSError:
        return None
    return (st.st_dev, st.st_ino, st.st_mtime_ns)


# ---------------------------------------------------------------------------
# Live process detection
# ---------------------------------------------------------------------------

class LiveFiles:
    """One system-wide `lsof` snapshot, queried by path prefix."""

    def __init__(self) -> None:
        exe = os.environ.get("PULP_REAPER_LSOF", "lsof")
        if shutil.which(exe) is None and not os.path.isfile(exe):
            raise InstrumentUnavailable(f"{exe} not found")
        try:
            p = subprocess.run([exe, "-nP", "-w", "-F", "pn"], capture_output=True,
                               text=True, encoding="utf-8", timeout=600)
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise InstrumentUnavailable(f"lsof failed: {exc}") from exc
        # An unsuccessful listing may be partial: it can omit exactly the busy
        # checkout, and the self-listing control below cannot tell.
        if p.returncode != 0:
            raise InstrumentUnavailable(f"lsof exited {p.returncode}")
        pids: set[int] = set()
        paths: list[str] = []
        for line in p.stdout.splitlines():
            if line.startswith("p") and line[1:].isdigit():
                pids.add(int(line[1:]))
            elif line.startswith("n/"):
                paths.append(line[1:])
        # Control: lsof must list this very process. A listing that omits it
        # is blind (permissions, a stub, a truncated run), and an empty answer
        # from a blind instrument must not read as "nothing is running".
        if os.getpid() not in pids:
            raise InstrumentUnavailable("lsof output does not include this process")
        self.paths = sorted(set(paths))

    def busy(self, target: Path) -> bool:
        for t in {str(target), os.path.realpath(target)}:
            i = bisect.bisect_left(self.paths, t)
            while i < len(self.paths) and self.paths[i].startswith(t):
                s = self.paths[i]
                if s == t or s[len(t)] == "/":
                    return True
                i += 1
        return False


# ---------------------------------------------------------------------------
# Pull request state
# ---------------------------------------------------------------------------

class PrStates:
    """Pull request state for a commit, cached in memory and optionally on disk.

    The acting pass uses `PrStates(None, 0)`: nothing is read from or written
    to a cache, and a fresh instance is made for every removal.
    """

    def __init__(self, cache_file: Path | None, ttl_hours: float) -> None:
        self.cache_file = cache_file
        self.ttl = ttl_hours * 3600
        self.mem: dict[str, str] = {}
        self.disk: dict[str, dict] = {}
        self.calls = 0
        if cache_file and cache_file.is_file():
            try:
                self.disk = json.loads(cache_file.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                self.disk = {}

    def lookup(self, owner: str, repo: str, sha: str, default_branch: str | None = None) -> tuple[str, str]:
        """Return (state, detail); state is merged|closed|open|none|error.

        `merged` means merged into `default_branch`; a PR merged into any other
        branch reads as `closed`, because its commits are not in the default
        branch.
        """
        key = f"{owner}/{repo}@{sha}@{default_branch or ''}".lower()
        if key in self.mem:
            return self.mem[key], "cached"
        hit = self.disk.get(key)
        if hit and self.ttl and time.time() - hit.get("at", 0) < self.ttl:
            self.mem[key] = hit["state"]
            return hit["state"], "cached"
        env_name = PROVIDERS.get(owner.lower())
        if env_name is None:
            return "error", f"no PR provider for owner {owner}"
        exe = os.environ.get(env_name, PROVIDER_DEFAULTS[env_name])
        if shutil.which(exe) is None and not os.path.isfile(exe):
            return "error", f"{exe} not found"
        self.calls += 1
        rc, out = run([exe, "api", f"repos/{owner}/{repo}/commits/{sha}/pulls"], timeout=120)
        try:
            prs = json.loads(out)
        except ValueError:
            prs = None
        if rc != 0 or not isinstance(prs, list):
            return "error", f"{exe} api failed (rc={rc})"
        state = "none"
        for pr in prs:
            if not isinstance(pr, dict):
                return "error", "unexpected API payload"
            if pr.get("state") == "open":
                state = "open"
                break
            base = (pr.get("base") or {}).get("ref") if isinstance(pr.get("base"), dict) else None
            if pr.get("merged_at") and (default_branch is None or base == default_branch):
                state = "merged"
            elif pr.get("state") == "closed" and state != "merged":
                state = "closed"
        self.mem[key] = state
        if self.ttl and state in ("merged", "closed"):
            self.disk[key] = {"state": state, "at": time.time()}
        return state, "api"

    def save(self) -> None:
        if not self.cache_file or not self.ttl:
            return
        try:
            self.cache_file.parent.mkdir(parents=True, exist_ok=True)
            tmp = self.cache_file.with_suffix(".tmp")
            tmp.write_text(json.dumps(self.disk), encoding="utf-8")
            os.replace(tmp, self.cache_file)
        except OSError:
            pass


# ---------------------------------------------------------------------------
# Quarantine journal
# ---------------------------------------------------------------------------

class Journal:
    """Records every `.reaping-*` path this tool created, before it creates it.

    A quarantine is trusted only when the journal names its path and the object
    there still has the recorded device and inode, so a person's own directory
    that happens to start with `.reaping-` is never mistaken for one.
    """

    def __init__(self, root: Path) -> None:
        self.path = root / JOURNAL_NAME
        self.entries: dict[str, dict] = {}
        try:
            data = json.loads(self.path.read_text(encoding="utf-8"))
            if isinstance(data, dict) and isinstance(data.get("quarantines"), dict):
                self.entries = data["quarantines"]
        except (OSError, ValueError):
            self.entries = {}

    def _write(self) -> None:
        tmp = self.path.with_suffix(".tmp")
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump({"quarantines": self.entries}, f)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, self.path)

    def record(self, quarantine: Path, dev: int, ino: int, kind: str, original: Path) -> None:
        self.entries[str(quarantine)] = {"dev": dev, "ino": ino, "kind": kind, "original": str(original)}
        self._write()

    def forget(self, quarantine: Path) -> None:
        if self.entries.pop(str(quarantine), None) is not None:
            self._write()

    def verified(self, path: Path) -> bool:
        entry = self.entries.get(str(path))
        if not entry:
            return False
        st = ident(path)
        return st is not None and st[0] == entry.get("dev") and st[1] == entry.get("ino") \
            and not path.is_symlink()

    def pending(self) -> list[tuple[Path, dict]]:
        return [(Path(k), v) for k, v in sorted(self.entries.items()) if self.verified(Path(k))]


# ---------------------------------------------------------------------------
# Filesystem measurements
# ---------------------------------------------------------------------------

def modified_since(path: Path, cutoff: float) -> bool | None:
    """True when anything under path is newer than cutoff; None if unknown."""
    stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(cutoff))
    try:
        p = subprocess.run(["find", os.path.realpath(path), "-newermt", stamp,
                            "-print", "-quit"], capture_output=True, text=True, encoding="utf-8",
                           timeout=1800)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if p.stdout.strip():
        return True
    return False if p.returncode == 0 else None


def disk_bytes(path: Path) -> int:
    rc, out = run(["du", "-sk", str(path)], timeout=1800)
    try:
        return int(out.split()[0]) * 1024 if out.strip() else 0
    except (ValueError, IndexError):
        return 0


def is_checkout(path: Path) -> bool:
    return (path / ".git").exists() and not path.is_symlink()


def safe_scandir(d: Path):
    try:
        return list(os.scandir(d))
    except OSError:
        return []


def find_checkouts(root: Path, ctx: "Context", max_depth: int = 3) -> list[Path]:
    """Directories holding a `.git`, not descending into a checkout."""
    found: list[Path] = []

    def walk(d: Path, depth: int) -> None:
        for e in sorted(safe_scandir(d), key=lambda e: e.name):
            if e.is_symlink() or not e.is_dir(follow_symlinks=False):
                continue
            p = Path(e.path)
            if ctx.quarantined(p):
                continue
            if is_checkout(p):
                found.append(p)
            elif depth < max_depth:
                walk(p, depth + 1)

    walk(root, 1)
    return found


def looks_bare(names: set[str]) -> bool:
    return {"HEAD", "objects", "refs"} <= names


def contains_git(path: Path, skip_git_in: set[str] | None = None) -> str | None:
    """The first git repository (a `.git` entry or a bare repository) under path.

    `skip_git_in` names directories whose own `.git` is already assessed.
    Returns "unreadable: ..." when the walk cannot finish, so an unreadable
    directory cannot hide a repository. Links are not followed.
    """
    skip_git_in = skip_git_in or set()
    problems: list[str] = []

    def onerror(exc: OSError) -> None:
        problems.append(str(exc))

    for dirpath, dirs, files in os.walk(path, followlinks=False, onerror=onerror):
        names = set(dirs) | set(files)
        if ".git" in names and dirpath not in skip_git_in:
            return os.path.join(dirpath, ".git")
        if ".git" not in names and looks_bare(names):
            return dirpath
        dirs[:] = [d for d in dirs if d != ".git"]
    return f"unreadable: {problems[0]}" if problems else None


def matches(name: str, patterns: tuple[str, ...]) -> bool:
    return any(fnmatch.fnmatch(name.lower(), pat) for pat in patterns)


def parse_remote(url: str) -> tuple[str, str] | None:
    m = re.match(r"^(?:git@github\.com:|ssh://git@github\.com/|https://github\.com/)"
                 r"([^/\s]+)/([^/\s]+?)(?:\.git)?/?$", url.strip())
    return (m.group(1), m.group(2)) if m else None


# ---------------------------------------------------------------------------
# Assessment
# ---------------------------------------------------------------------------

@dataclass
class Item:
    kind: str            # lane | build | artifact | leftover
    path: Path
    lane: str
    bytes: int = 0
    reclaimable: bool = False
    reasons: list[str] = field(default_factory=list)
    ident: tuple[int, int, int] | None = None
    cutoff: float = 0.0   # the idle cutoff its gate used; checked again after the rename


@dataclass
class Context:
    root: Path
    live: LiveFiles
    prs: PrStates
    journal: Journal
    idle_cutoff: float
    lane_cutoff: float

    def quarantined(self, path: Path) -> bool:
        return self.journal.verified(path)


def keep_marked(path: Path) -> bool:
    return (path / KEEP_MARKER).exists()


def keep_above(path: Path, ctx: Context) -> str | None:
    """A keep marker on `path` or any directory above it up to the root."""
    p = path
    while True:
        if keep_marked(p):
            return f"{KEEP_MARKER} present on {p.name or str(p)}"
        if p == ctx.root or p.parent == p:
            return None
        p = p.parent


def tracked_clean(co: Path) -> bool:
    rc, out = git(co, "status", "--porcelain", "--untracked-files=no")
    return rc == 0 and not out.strip()


def is_tracked(co: Path, name: str) -> bool:
    rc, out = git(co, "ls-files", "--", name)
    return rc != 0 or bool(out.strip())


def origin_url(co: Path) -> str | None:
    # The configured value, not `git remote get-url`, which applies insteadOf.
    rc, url = git(co, "config", "--get", "remote.origin.url")
    return url.strip() if rc == 0 and url.strip() else None


def merged_state(co: Path, ctx: Context, allow_closed: bool = True) -> tuple[bool, str]:
    rc, head = git(co, "rev-parse", "HEAD")
    head = head.strip()
    if rc != 0 or not head:
        return False, "HEAD unreadable"
    rc, ref = git(co, "symbolic-ref", "--short", "refs/remotes/origin/HEAD")
    default = ref.strip().split("/", 1)[-1] if rc == 0 and ref.strip() else None
    candidates = [ref.strip()] if rc == 0 and ref.strip() else []
    candidates += ["origin/main", "origin/master"]
    for c in candidates:
        if git(co, "rev-parse", "--verify", "--quiet", f"refs/remotes/{c}")[0] != 0:
            continue
        if git(co, "merge-base", "--is-ancestor", head, f"refs/remotes/{c}")[0] == 0:
            return True, f"HEAD is in {c}"
        break
    url = origin_url(co)
    parsed = parse_remote(url) if url else None
    if parsed is None:
        return False, "origin is not a recognised GitHub remote"
    state, detail = ctx.prs.lookup(parsed[0], parsed[1], head, default)
    if state == "merged" or (state == "closed" and allow_closed):
        return True, f"PR {state}"
    if state == "closed":
        return False, "PR closed without a merge; only a merged head may take its lane"
    if state == "none":
        return False, "HEAD is not in the default branch and has no PR"
    return False, f"PR state {state}: {detail}"


def durable_copies(co: Path, ctx: Context) -> tuple[bool, str]:
    """Every local branch, tag and ref has a durable copy on the remote right now.

    The remote is asked (`git ls-remote`), never the local remote-tracking refs:
    a deleted or force-pushed branch still has a tracking ref here. A ref tip is
    durable when it is, or is an ancestor of, a tip the remote reports now (that
    tip must be present locally to prove it), or when it is the head of a pull
    request merged into the default branch.
    """
    rc, out = git(co, "ls-remote", "--symref", "origin", timeout=120)
    if rc != 0 or not out.strip():
        return False, "the remote could not be listed"
    tips: set[str] = set()
    default = None
    for line in out.splitlines():
        parts = line.split("\t")
        if line.startswith("ref: ") and len(parts) == 2 and parts[1] == "HEAD":
            default = parts[0][len("ref: refs/heads/"):] if parts[0].startswith("ref: refs/heads/") else None
        elif len(parts) == 2 and re.fullmatch(r"[0-9a-f]{40,64}", parts[0]):
            tips.add(parts[0])
    if not tips:
        return False, "the remote reported no refs"
    rc, refs = git(co, "for-each-ref", "--format=%(objectname) %(refname)")
    if rc != 0:
        return False, "local refs unreadable"
    local: dict[str, str] = {}
    for line in refs.splitlines():
        sha, _, name = line.partition(" ")
        if name and not name.startswith("refs/remotes/") and not name.startswith("refs/stash"):
            local[sha] = name
    rc, head = git(co, "rev-parse", "HEAD")
    if rc == 0 and head.strip():
        local.setdefault(head.strip(), "HEAD")
    url = origin_url(co)
    parsed = parse_remote(url) if url else None
    for sha, name in sorted(local.items(), key=lambda kv: kv[1]):
        if sha in tips:
            continue
        if any(git(co, "merge-base", "--is-ancestor", sha, tip)[0] == 0 for tip in tips):
            continue
        if parsed is None:
            return False, f"{name} is not on the remote and origin is not a recognised GitHub remote"
        state, detail = ctx.prs.lookup(parsed[0], parsed[1], sha, default)
        if state != "merged":
            return False, f"{name} has no durable copy on the remote (PR state {state})"
    return True, "every ref is on the remote"


def stash_present(co: Path) -> bool:
    rc, stash = git(co, "stash", "list")
    return rc != 0 or bool(stash.strip())


def owns_linked_worktrees(co: Path) -> bool:
    """True when other worktrees were added from this clone.

    Their administrative data lives in this clone's `.git/worktrees`, so
    removing the clone breaks checkouts that sit outside the lane.
    """
    gitdir = co / ".git"
    if not gitdir.is_dir():
        return False
    try:
        return any(os.scandir(gitdir / "worktrees"))
    except FileNotFoundError:
        return False
    except OSError:
        return True


def lineage_active(co: Path) -> bool:
    """True when the worktree lineage registry records an active branch."""
    rc, out = git(co, "config", "--local", "--get-regexp", r"^branch\..*\.pulpworktreestatus$")
    if rc not in (0, 1):
        return True
    return any(line.split()[-1:] == ["active"] for line in out.splitlines())


def candidates(co: Path, ctx: Context) -> list[tuple[str, Path]]:
    """Top-level entries that may be reclaimed: build output, or enrolled as disposable."""
    out: list[tuple[str, Path]] = []
    for e in sorted(safe_scandir(co), key=lambda e: e.name):
        if e.name == ".git" or e.is_symlink() or not e.is_dir(follow_symlinks=False):
            continue
        p = Path(e.path)
        if matches(e.name, BUILD_PATTERNS):
            out.append(("build", p))
        elif (p / DISPOSABLE_MARKER).is_file():
            out.append(("artifact", p))
    return out


def status_strays(co: Path, ctx: Context, ignored: bool) -> list[str]:
    args = ["status", "--porcelain", "--untracked-files=normal"] + (["--ignored"] if ignored else [])
    rc, out = git(co, *args)
    if rc != 0:
        return ["status failed"]
    known = {p.name for _, p in candidates(co, ctx)}
    prefix = "!! " if ignored else "?? "
    strays = []
    for line in out.splitlines():
        if line.startswith(prefix):
            top = line[3:].strip('"').split("/")[0]
            if top not in known:
                strays.append(top)
    return strays


def lane_level_strays(lane_dir: Path, checkouts: list[Path], ctx: Context) -> list[str]:
    """Paths under the lane that lie outside every checkout.

    Wrapper directories that lead to a checkout are walked; anything else
    (notes, scratch files, a directory with no checkout, a `.reaping-*` entry
    the journal does not vouch for) is retained data.
    """
    ckset = {str(c) for c in checkouts}
    ancestors = {str(a) for c in checkouts for a in c.parents}
    strays: list[str] = []

    def walk(d: Path) -> None:
        for e in safe_scandir(d):
            p = str(Path(e.path))
            if p in ckset or ctx.quarantined(Path(p)):
                continue
            if p in ancestors and e.is_dir(follow_symlinks=False):
                walk(Path(e.path))
            else:
                strays.append(os.path.relpath(p, lane_dir))

    if str(lane_dir) not in ckset:
        walk(lane_dir)
    return strays


def checkout_gate(co: Path, ctx: Context) -> str | None:
    """Return the reason the checkout blocks reclamation, or None."""
    recent = modified_since(co, ctx.idle_cutoff)
    if recent is None:
        return "idle check could not run"
    if recent:
        return "modified within the idle window"
    if ctx.live.busy(co):
        return "live process under the checkout"
    if not tracked_clean(co):
        return "tracked tree is dirty"
    ok, why = merged_state(co, ctx)
    if not ok:
        return why
    return None


def assess_checkout(co: Path, lane: str, lane_dir: Path, ctx: Context) -> list[Item]:
    items: list[Item] = []
    cands = candidates(co, ctx)
    if not cands:
        return items
    # An opt-out marker on the checkout, a wrapper above it, the lane or the
    # root holds everything beneath it.
    veto = keep_above(co, ctx)
    block = None  # evaluated lazily so a checkout with no candidate costs nothing
    for kind, p in cands:
        item = Item(kind, p, lane, disk_bytes(p), ident=ident(p), cutoff=ctx.idle_cutoff)
        if veto:
            item.reasons.append(veto)
        elif is_tracked(co, p.name):
            item.reasons.append("entry holds tracked files")
        elif keep_marked(p):
            item.reasons.append(f"{KEEP_MARKER} present")
        elif (nested := contains_git(p)) is not None:
            item.reasons.append(f"holds a git repository ({nested})")
        else:
            if block is None:
                block = checkout_gate(co, ctx) or ""
            if block:
                item.reasons.append(block)
        item.reclaimable = not item.reasons
        items.append(item)
    return items


def assess_lane(lane_dir: Path, checkouts: list[Path], ctx: Context) -> Item:
    """Item for the whole lane: reclaimable when every guard holds, else the reason."""
    item = Item("lane", lane_dir, lane_dir.name, ident=ident(lane_dir), cutoff=ctx.lane_cutoff)
    if not checkouts:
        item.reasons.append("no git checkout in lane")
        return item
    if veto := keep_above(lane_dir, ctx):
        item.reasons.append(veto)
        return item
    for co in checkouts:
        if (co / ".git").is_file():
            item.reasons.append(f"{co.name} is a linked worktree or submodule checkout")
            return item
    ckset = {str(c) for c in checkouts}
    hit = contains_git(lane_dir, skip_git_in=ckset)
    if hit is not None:
        item.reasons.append(f"unassessed git repository at {os.path.relpath(hit, lane_dir)}")
        return item
    recent = modified_since(lane_dir, ctx.lane_cutoff)
    if recent is None:
        item.reasons.append("idle check could not run")
        return item
    if recent:
        item.reasons.append("modified within the lane idle window")
        return item
    if ctx.live.busy(lane_dir):
        item.reasons.append("live process under the lane")
        return item
    lane_strays = lane_level_strays(lane_dir, checkouts, ctx)
    if lane_strays:
        item.reasons.append(f"untracked data outside any checkout ({lane_strays[0]})")
        return item
    for co in checkouts:
        if keep_above(co, ctx):
            item.reasons.append(f"{keep_above(co, ctx)}")
            return item
        marked = [p.name for _, p in candidates(co, ctx) if keep_marked(p)]
        if marked:
            item.reasons.append(f"{co.name}: {KEEP_MARKER} present in {marked[0]}")
            return item
        if owns_linked_worktrees(co):
            item.reasons.append(f"{co.name}: other worktrees were added from this clone")
            return item
        if lineage_active(co):
            item.reasons.append(f"{co.name}: worktree lineage records an active branch")
            return item
        if not tracked_clean(co):
            item.reasons.append(f"{co.name}: tracked tree is dirty")
            return item
        strays = status_strays(co, ctx, ignored=False)
        if strays:
            item.reasons.append(f"{co.name}: untracked files outside enrolled dirs ({strays[0]})")
            return item
        ignored = status_strays(co, ctx, ignored=True)
        if ignored:
            item.reasons.append(f"{co.name}: git-ignored files outside enrolled dirs ({ignored[0]})")
            return item
        if stash_present(co):
            item.reasons.append(f"{co.name}: a stash holds changes")
            return item
        ok, why = merged_state(co, ctx, allow_closed=False)
        if not ok:
            item.reasons.append(f"{co.name}: {why}")
            return item
        ok, why = durable_copies(co, ctx)
        if not ok:
            item.reasons.append(f"{co.name}: {why}")
            return item
    item.reclaimable = True
    return item


def lane_dirs(root: Path) -> list[Path]:
    try:
        return sorted(Path(e.path) for e in os.scandir(root)
                      if e.is_dir(follow_symlinks=False) and not e.name.startswith(".")
                      and not e.name.startswith("_"))
    except OSError:
        return []


def assess_lane_tree(lane_dir: Path, ctx: Context) -> list[Item]:
    lane = lane_dir.name
    if veto := keep_above(lane_dir, ctx):
        # An opt-out on the lane or the root holds every descendant: no entry
        # is even offered.
        whole = Item("lane", lane_dir, lane, ident=ident(lane_dir))
        whole.reasons.append(veto)
        return [whole]
    checkouts = [lane_dir] if is_checkout(lane_dir) else find_checkouts(lane_dir, ctx)
    whole = assess_lane(lane_dir, checkouts, ctx)
    if whole.reclaimable:
        whole.bytes = disk_bytes(lane_dir)
        return [whole]
    items: list[Item] = []
    for co in checkouts:
        items.extend(assess_checkout(co, lane, lane_dir, ctx))
    items.append(whole)  # always last; non-reclaimable lanes carry the reason
    return items


def journal_items(ctx: Context) -> list[Item]:
    """Quarantines this tool made and did not finish deleting."""
    items = []
    for path, entry in ctx.journal.pending():
        try:
            lane = path.relative_to(ctx.root).parts[0]
        except (ValueError, IndexError):
            lane = path.parent.name
        it = Item("leftover", path, lane, disk_bytes(path), ident=ident(path))
        if not under(ctx.root, path):
            it.reasons.append("outside the root")
        elif keep_above(path.parent, ctx):
            it.reasons.append("a keep marker sits above it")
        elif ctx.live.busy(path):
            it.reasons.append("live process")
        it.reclaimable = not it.reasons
        items.append(it)
    return items


# ---------------------------------------------------------------------------
# Removal
# ---------------------------------------------------------------------------

def under(root: Path, path: Path) -> bool:
    r, p = os.path.realpath(root), os.path.realpath(path.parent)
    return (p == r or p.startswith(r + os.sep)) and os.path.realpath(path) != r


def remove(item: Item, root: Path, journal: Journal | None = None) -> str:
    """Rename then delete. Only ever deletes the renamed `.reaping-*` path."""
    journal = journal or Journal(root)
    p = item.path
    if p.is_symlink() or not p.exists():
        return "skipped: path is a symlink or missing"
    if not under(root, p):
        return "refused: path is outside the root"
    if item.kind == "lane" and p.parent.resolve() != root.resolve():
        return "refused: lane is not directly under the root"
    if p.name in ("", ".", "..", ".git"):
        return "refused: unsafe name"
    if item.kind == "leftover":
        if not journal.verified(p):
            return "refused: not a quarantine this tool recorded"
        target = p
    else:
        if item.kind != "lane" and not is_checkout(p.parent) and p.parent.parent != root:
            return "refused: entry is not directly inside a checkout"
        now = ident(p)
        if item.ident is not None and (now is None or now[:2] != item.ident[:2]):
            return "refused: the object changed since it was assessed"
        target = p.parent / f"{REAPING_PREFIX}{p.name}-{os.getpid()}-{int(time.time())}"
        # The intent is recorded before the rename, so a crash between the two
        # leaves a journal row for a path that does not exist (ignored), never
        # a quarantine the journal cannot vouch for.
        journal.record(target, now[0], now[1], item.kind, p)
        try:
            os.rename(p, target)
        except OSError as exc:
            journal.forget(target)
            return f"rename failed: {exc}"
        after = ident(target)
        if after is None or after[:2] != now[:2] or target.is_symlink():
            return _put_back(target, p, journal, "refused: renamed path failed verification")
        # Gates that could have flipped while the object was assessed: a keep
        # marker or a write that landed after the last check puts it back.
        if keep_marked(target) or (item.cutoff and modified_since(target, item.cutoff) is not False):
            return _put_back(target, p, journal, "refused: it changed while it was being removed")
    try:
        if target.is_dir():
            shutil.rmtree(target)
        else:
            target.unlink()
    except OSError as exc:
        return f"renamed to {target.name}; delete incomplete: {exc}"
    journal.forget(target)
    return "removed"


def _put_back(target: Path, original: Path, journal: Journal, message: str) -> str:
    try:
        os.rename(target, original)
        journal.forget(target)
        return message
    except OSError as exc:
        return f"{message}; and could not be put back ({exc}); it stays recorded as {target.name}"


# ---------------------------------------------------------------------------
# Driver
# ---------------------------------------------------------------------------

def human(n: int) -> str:
    v = float(n)
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if v < 1024 or unit == "TiB":
            return f"{v:.1f} {unit}" if unit != "B" else f"{int(v)} B"
        v /= 1024
    return str(n)


def build_context(args: argparse.Namespace, live: LiveFiles, prs: PrStates, journal: Journal) -> Context:
    now = time.time()
    return Context(Path(args.root), live, prs, journal, now - args.idle_hours * 3600,
                   now - args.lane_idle_days * 86400)


def collect(args: argparse.Namespace, ctx: Context) -> list[Item]:
    items: list[Item] = []
    for lane_dir in lane_dirs(ctx.root):
        if args.lane and lane_dir.name not in args.lane:
            continue
        items.extend(assess_lane_tree(lane_dir, ctx))
    if not args.lane:
        items.extend(journal_items(ctx))
    return items


def plan_id(root: Path, items: list[Item]) -> str:
    """Names the exact set of targets, each bound to the object that was assessed."""
    rows = sorted(f"{i.kind}\0{i.path}\0{i.ident[0]}\0{i.ident[1]}\0{i.ident[2]}"
                  for i in items if i.reclaimable and i.ident)
    return hashlib.sha256(("\n".join([str(os.path.realpath(root)), *rows])).encode()).hexdigest()[:16]


def summarize(items: list[Item]) -> dict[str, dict]:
    lanes: dict[str, dict] = {}
    for it in items:
        row = lanes.setdefault(it.lane, {"reclaimable": 0, "held": 0, "entries": []})
        if it.reclaimable:
            row["reclaimable"] += it.bytes
        elif it.kind != "lane":
            row["held"] += it.bytes
        if it.kind != "lane" or it.reclaimable or it.reasons:
            row["entries"].append({"kind": it.kind, "path": str(it.path), "bytes": it.bytes,
                                   "reclaimable": it.reclaimable, "reasons": it.reasons})
    return lanes


def reassess(item: Item, args: argparse.Namespace, root: Path, journal: Journal) -> tuple[Item | None, str]:
    """Assess one planned target again from scratch: fresh listing, no cached PR answers."""
    try:
        live = LiveFiles()
    except InstrumentUnavailable as exc:
        return None, f"process listing unavailable ({exc})"
    now = time.time()
    ctx = Context(root, live, PrStates(None, 0), journal, now - args.idle_hours * 3600,
                  now - args.lane_idle_days * 86400)
    if item.kind == "leftover":
        again = [i for i in journal_items(ctx) if i.path == item.path]
    else:
        lane_dir = item.path if item.kind == "lane" else next(
            (a for a in item.path.parents if a.parent == root), None)
        if lane_dir is None:
            return None, "not under a lane"
        again = [i for i in assess_lane_tree(lane_dir, ctx) if i.kind == item.kind and i.path == item.path]
    if not again:
        return None, "no longer a candidate"
    fresh = again[0]
    if not fresh.reclaimable:
        return None, "no longer reclaimable: " + "; ".join(fresh.reasons)
    if item.ident and (fresh.ident is None or fresh.ident[:2] != item.ident[:2]):
        return None, "the object was replaced since the plan"
    return fresh, ""


def nonneg(text: str) -> float:
    value = float(text)
    if not math.isfinite(value) or value < 0:
        raise argparse.ArgumentTypeError("must be a finite number, zero or more")
    return value


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--root", required=True, help="directory holding one subdirectory per lane")
    ap.add_argument("--yes", action="store_true", help="delete; needs --plan-id from a dry run")
    ap.add_argument("--plan-id", help="plan id printed by the dry run that was reviewed")
    ap.add_argument("--idle-hours", type=nonneg, default=DEFAULT_IDLE_HOURS)
    ap.add_argument("--lane-idle-days", type=nonneg, default=DEFAULT_LANE_IDLE_DAYS)
    ap.add_argument("--cache-file", default=os.path.expanduser("~/.cache/pulp/lane-reaper/pr-states.json"))
    ap.add_argument("--cache-ttl-hours", type=nonneg, default=DEFAULT_CACHE_TTL_HOURS)
    ap.add_argument("--lane", action="append", help="limit to this lane (repeatable)")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--verbose", action="store_true", help="explain every held entry")
    args = ap.parse_args(argv)

    root = Path(args.root)
    if not root.is_dir():
        print(f"clean_lane_builds: root {root} is not a directory", file=sys.stderr)
        return EXIT_REFUSED
    if root.resolve().name != ROOT_NAME and not (root / ROOT_MARKER).exists():
        print(f"clean_lane_builds: refusing root {root}: it must be a directory named "
              f"'{ROOT_NAME}' or hold a {ROOT_MARKER} file, so a checkout directory is "
              "never mistaken for a lane root", file=sys.stderr)
        return EXIT_REFUSED
    if args.yes and not args.plan_id:
        print("clean_lane_builds: refusing to act: --yes needs --plan-id from a dry run "
              "that a person reviewed", file=sys.stderr)
        return EXIT_REFUSED
    if args.plan_id and not args.yes:
        print("clean_lane_builds: --plan-id only applies with --yes", file=sys.stderr)
        return EXIT_REFUSED
    lock = None
    if args.yes:
        try:
            lock = open(root / LOCK_NAME, "w", encoding="utf-8")
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            print("clean_lane_builds: another reaper holds the lock on this root", file=sys.stderr)
            return EXIT_REFUSED
    try:
        live = LiveFiles()
    except InstrumentUnavailable as exc:
        print(f"clean_lane_builds: refusing to run, process listing unavailable: {exc}",
              file=sys.stderr)
        return EXIT_INSTRUMENT_UNAVAILABLE
    # The acting pass keeps no PR answers between lookups; a dry run may cache.
    prs = PrStates(None, 0) if args.yes else PrStates(
        Path(args.cache_file) if args.cache_file else None, args.cache_ttl_hours)
    journal = Journal(root)
    ctx = build_context(args, live, prs, journal)
    items = collect(args, ctx)
    prs.save()
    pid = plan_id(root, items)

    results: dict[str, str] = {}
    if args.yes:
        if args.plan_id != pid:
            print(f"clean_lane_builds: refusing to act: the plan changed since it was approved "
                  f"(now {pid}, approved {args.plan_id}); run the dry run again", file=sys.stderr)
            return EXIT_REFUSED
        for it in items:
            if not it.reclaimable:
                continue
            fresh, why = reassess(it, args, root, journal)
            if fresh is None:
                results[str(it.path)] = f"skipped: {why}"
                continue
            results[str(it.path)] = remove(fresh, root, journal)

    lanes = summarize(items)
    total = sum(r["reclaimable"] for r in lanes.values())
    held = sum(r["held"] for r in lanes.values())
    failed = any(r.startswith(("refused", "rename failed", "renamed to")) for r in results.values())
    if args.json:
        print(json.dumps({"dry_run": not args.yes, "root": str(root), "plan_id": pid, "lanes": lanes,
                          "reclaimable_bytes": total, "held_bytes": held,
                          "api_calls": prs.calls, "results": results}, indent=2))
        return 1 if failed else 0
    mode = "ACTING" if args.yes else "DRY RUN (nothing is deleted)"
    print(f"clean_lane_builds: {mode}; root {root}; plan-id {pid}")
    print(f"{'lane':44} {'reclaimable':>12} {'held':>12}")
    for lane, row in sorted(lanes.items(), key=lambda kv: -kv[1]["reclaimable"]):
        if row["reclaimable"] == 0 and row["held"] == 0 and not args.verbose:
            continue
        print(f"{lane:44} {human(row['reclaimable']):>12} {human(row['held']):>12}")
        if args.verbose:
            for e in row["entries"]:
                tag = "RECLAIM" if e["reclaimable"] else "held   "
                why = "; ".join(e["reasons"])
                print(f"    {tag} {e['kind']:8} {human(e['bytes']):>10} {e['path']} {why}")
    print(f"TOTAL reclaimable {human(total)}; held {human(held)}; "
          f"PR API calls {prs.calls}")
    for path, res in results.items():
        print(f"  {res}: {path}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
