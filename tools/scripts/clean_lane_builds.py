#!/usr/bin/env python3
"""Reclaim build directories, marked artifact directories and finished lane clones.

Agent lanes live in plain clones under a root such as
`<worktrees>/lanes/<lane>/<clone>`. `git worktree` based reapers
(`clean_worktree_builds.sh`, `clean_build_cov.sh`) never see them, so each
finished lane leaves tens of gigabytes behind. This tool covers that case.

It is a DRY RUN by default: it lists what it would reclaim and prints a plan
id. `--yes --plan-id <id>` acts on exactly that plan. Per lane it considers:

  * build output directories at the top level of a checkout (`build`,
    `build-*`, `build_*`, `_build`, `.build`, `DerivedData`) that prove they
    are CMake build trees: a `CMakeCache.txt` whose `CMAKE_CACHEFILE_DIR` is
    the directory itself. A build-named directory without that proof is data;
  * directories a person enrolled as disposable by putting a
    `.reaper-disposable` file in them (an extracted SDK copy, a package
    staging tree). Nothing else is ever guessed to be disposable: a directory
    that merely looks like an artifact is data;
  * whole lane directories that are finished.

A build or enrolled entry is reclaimable only when ALL of these hold:

  1. the checkout's HEAD is an ancestor of the remote default branch, or a
     pull request containing HEAD is merged into the default branch or closed
     and none is open (`ghread` for Generous-Corp, `ghapp` for danielraffel);
     a merge into an unknown default branch never counts;
  2. nothing in the checkout was modified in the last `--idle-hours` (48),
     apart from this pass's own removals;
  3. no live process has a cwd or open file under the checkout;
  4. the tracked tree is clean, no tracked path is marked assume-unchanged or
     skip-worktree, and no graft, shallow boundary or replace ref changes the
     clone's ancestry;
  5. the entry holds no tracked file, no `.reaper-keep` marker, no
     `.reaping-*` entry at any depth, and no git repository or worktree
     metadata anywhere inside it;
  6. no `.reaper-keep` marker sits on the entry, its checkout, any wrapper
     directory above it, its lane or the root.

A whole lane is reclaimable only when every checkout in it has a head that
reached the default branch or a merged PR (a closed, unmerged PR frees builds
but never the lane), is clean (rule 4, with no untracked or git-ignored files
outside build and enrolled entries), owns no linked worktree, records no active
worktree lineage, and every ref it holds is durable. Remote-tracking refs count
as refs: a stale one can be the last copy of history the server deleted. A
commit is durable when it is reachable from a tip `git ls-remote` reports now
(and that tip is present locally to prove it), or when it is exactly the head
of a pull request merged into the known default branch. An annotated tag is
durable only when the remote reports that exact tag object. The lane holds no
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
scratch (a fresh process listing, no cached PR answers) and its identity must
match the plan. The removal is bound to the parent directory it was assessed
in: the parent is opened without following links, its identity checked, and
the entry renamed to a `.reaping-*` name and deleted through that open
directory. After the rename a fresh process listing, the keep markers on the
entry and every directory above it, and the idle gate are checked once more,
and any doubt renames the entry back. `--yes` refuses to run on a Python that
cannot remove a tree through an open directory without following links.

Git runs only under trusted configuration: no system config, the operator's
`PULP_REAPER_GIT_CONFIG` file (or none) as global config, overrides for every
core setting that can run a program, and no inherited GIT_* variables. No git
process reads a clone's own config file: it is read once as text, a clone that
sets any key outside a fixed allowlist (a filter or diff driver, a URL rewrite,
an include, an ssh or credential helper) is held, and every later git command
runs against a private gitdir whose config is that snapshot. A clone with
initialized submodules is held. The remote is listed live at the canonical GitHub URL
built from origin's owner and repository, outside the clone, and only for an
owner with a PR provider; its default branch and tip come from that listing,
never from local tracking refs.

Acting binds each target to the plan by its identity, its modification time
and a digest of every descendant (identity, modification and change times, and
the contents of files up to 64 KiB), and refuses on any difference.

Retention boundary: a whole lane is judged by its refs, working tree, stash and
any unfinished merge, rebase, cherry-pick, revert or bisect (which holds it).
Commits that only a reflog still reaches are not retained.

An interrupted removal leaves a `.reaping-*` directory. The tool never deletes
one: it reports it as a leftover that needs a person, and it holds its lane.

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
import tempfile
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
LOCK_NAME = ".lane-reaper.lock"
CMAKE_CACHE = "CMakeCache.txt"
EXIT_REFUSED = 2
EXIT_INSTRUMENT_UNAVAILABLE = 3

BUILD_PATTERNS = ("build", "build-*", "build_*", "_build", ".build", "deriveddata")

PROVIDERS = {"generous-corp": "PULP_REAPER_GHREAD", "danielraffel": "PULP_REAPER_GHAPP"}
PROVIDER_DEFAULTS = {"PULP_REAPER_GHREAD": "ghread", "PULP_REAPER_GHAPP": "ghapp"}


class InstrumentUnavailable(RuntimeError):
    """A required measurement (lsof) cannot be trusted; nothing may be reaped."""


TRUSTED_CONFIG_ENV = "PULP_REAPER_GIT_CONFIG"

# Overrides for every core setting that can run a program or redirect what git
# reads. They take precedence over any config git reads.
GIT_OVERRIDES = (
    "core.hooksPath=/dev/null", "core.fsmonitor=false", "core.untrackedCache=false",
    "core.sshCommand=ssh", "core.askPass=", "core.pager=cat", "core.editor=true",
    "core.alternateRefsCommand=", "credential.helper=", "protocol.allow=never",
    "protocol.ssh.allow=always", "protocol.https.allow=always", "protocol.file.allow=always",
    "submodule.recurse=false", "diff.ignoreSubmodules=all", "status.submoduleSummary=false",
)

# Clone-local config keys the reaper trusts. Anything else (a filter or diff
# driver, a URL rewrite, an include, a credential or ssh helper, a worktree
# config extension) leaves the checkout unassessed and held.
LOCAL_KEY_ALLOW = re.compile(
    r"^(?:core\.(?:repositoryformatversion|filemode|bare|logallrefupdates|ignorecase|"
    r"precomposeunicode|symlinks|autocrlf|eol|safecrlf|hookspath|fsmonitor|untrackedcache|checkstat|"
    r"trustctime|quotepath|abbrev|commentchar|whitespace|sparsecheckout|sparsecheckoutcone|"
    r"splitindex|preloadindex|bigfilethreshold|compression|looseobjects|packedrefstimeout|"
    r"multipackindex|commitgraph|deltabasecachelimit)|"
    r"remote\.[^.]+\.(?:url|fetch|tagopt|prune|prunetags|promisor|partialclonefilter)|"
    r"branch\.[^.]+\.(?:remote|merge|rebase|description|pulp[a-z]*)|"
    r"user\.(?:name|email|signingkey)|commit\.gpgsign|tag\.gpgsign|gpg\.format|"
    r"pull\.(?:rebase|ff)|push\.(?:default|autosetupremote|followtags)|fetch\.(?:prune|prunetags|writecommitgraph)|"
    r"gc\.[a-z]+|maintenance\.[a-z.]+|rerere\.(?:enabled|autoupdate)|init\.defaultbranch|"
    r"extensions\.(?:objectformat|partialclone|refstorage)|index\.[a-z]+|feature\.[a-z]+|"
    r"advice\.[a-z]+|color\.[a-z.]+|log\.[a-z]+|status\.[a-z]+|diff\.(?:algorithm|renames|colormoved)|"
    r"submodule\.[^.]+\.(?:url|active|update|branch)|lfs\.repositoryformatversion|"
    r"worktree\.guessremote|rebase\.[a-z]+|merge\.(?:conflictstyle|ff)|"
    r"pulp[a-z]*\.[a-z0-9.\-]+)$"
)


def git_env() -> dict[str, str]:
    """The environment for every git run: no inherited git state, trusted config only.

    `PULP_REAPER_GIT_CONFIG` names an operator-owned global config (for example
    an SSH rewrite for github.com); without it no global or system config is
    read at all.
    """
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env["GIT_CONFIG_NOSYSTEM"] = "1"
    env["GIT_CONFIG_GLOBAL"] = os.environ.get(TRUSTED_CONFIG_ENV) or os.devnull
    # Reading status must not refresh the index: that would stamp every
    # checkout as recently modified and defeat the idle gate.
    env["GIT_OPTIONAL_LOCKS"] = "0"
    env["GIT_TERMINAL_PROMPT"] = "0"
    env["GIT_NO_REPLACE_OBJECTS"] = "1"
    env["GIT_ATTR_NOSYSTEM"] = "1"
    return env


def git_argv(*args: str) -> list[str]:
    argv = ["git"]
    for override in GIT_OVERRIDES:
        argv += ["-c", override]
    return argv + list(args)


def run(cmd: list[str], cwd: str | Path | None = None, timeout: float = 600,
        stdin: str | None = None, env_extra: dict[str, str] | None = None) -> tuple[int, str]:
    env = git_env()
    env.update(env_extra or {})
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                           timeout=timeout, env=env, input=stdin)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return 127, str(exc)
    return p.returncode, p.stdout


# ---------------------------------------------------------------------------
# The git execution boundary
# ---------------------------------------------------------------------------
#
# No git process the reaper starts in a clone ever reads the clone's own config
# file. The config is read once, as text (reading runs nothing), and checked
# against LOCAL_KEY_ALLOW. Every later git command runs with GIT_DIR set to a
# private directory whose `config` is written from that snapshot, and whose
# objects, refs, logs, index and info are links into the clone. A config
# changed after the snapshot, a filter driver named by any attributes file
# included, is never seen, so nothing it names can run. A clone with
# initialized submodules is held: their config never passed the check.

# Entries of a clone's `.git` the private gitdir reaches through links. HEAD is
# copied instead: git reads a linked HEAD as a legacy symbolic ref.
GITDIR_LINKS = ("objects", "refs", "packed-refs", "logs", "info", "index", "reftable")


@dataclass
class Snapshot:
    """A clone's config as read once, and the private gitdir built from it."""
    keys: list[tuple[str, str | None]]
    gitdir: Path
    holder: tempfile.TemporaryDirectory


# Clone (real path) -> its snapshot. git() refuses a clone without one.
_SNAPSHOTS: dict[str, Snapshot] = {}
# Why the last snapshot of a clone was refused, by real path.
_REFUSED: dict[str, str] = {}


def read_config(co: Path) -> list[tuple[str, str | None]] | str:
    """The clone's own config file as (key, value) pairs, includes not followed; or why not."""
    gitdir = co / ".git"
    try:
        if not stat.S_ISDIR(os.lstat(gitdir).st_mode):
            return "its .git is not a directory (a linked worktree or submodule checkout)"
    except OSError:
        return "its .git cannot be read"
    rc, out = run(["git", "config", "--file", str(gitdir / "config"), "--no-includes",
                   "--null", "--list"], cwd=tempfile.gettempdir())
    if rc != 0:
        return "the clone's config cannot be read"
    keys = []
    for record in (r for r in out.split("\0") if r):
        key, newline, value = record.partition("\n")
        # A key with no value at all (an implicit boolean) stays valueless.
        keys.append((key, value if newline else None))
    return keys


def _config_text(keys: list[tuple[str, str | None]]) -> str:
    """Git config file text holding exactly `keys`, values and subsections quoted."""
    def quote(text: str) -> str:
        return '"' + text.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") \
            .replace("\t", "\\t") + '"'

    lines: list[str] = []
    for key, value in keys:
        section, _, rest = key.partition(".")
        sub, _, name = rest.rpartition(".")
        lines.append(f"[{section} {quote(sub)}]" if sub else f"[{section}]")
        lines.append(f"\t{name}" if value is None else f"\t{name} = {quote(value)}")
    return "\n".join(lines) + "\n"


def submodules_initialized(co: Path) -> bool:
    """True when the clone has initialized submodules (anything under `.git/modules`)."""
    modules = co / ".git" / "modules"
    try:
        st = os.lstat(modules)
    except FileNotFoundError:
        return False
    except OSError:
        return True
    if not stat.S_ISDIR(st.st_mode):
        return True
    try:
        with os.scandir(modules) as it:
            return any(True for _ in it)
    except OSError:
        return True


def snapshot_clone(co: Path) -> str | None:
    """Take the clone's config snapshot and build its private gitdir; or say why it is held."""
    key = os.path.realpath(co)
    old = _SNAPSHOTS.pop(key, None)
    if old is not None:
        old.holder.cleanup()
    _REFUSED.pop(key, None)
    keys = read_config(co)
    if isinstance(keys, str):
        _REFUSED[key] = keys
        return keys
    for name, _ in keys:
        if not LOCAL_KEY_ALLOW.match(name.lower()):
            why = f"the clone's config sets {name}, which the reaper does not run git under"
            _REFUSED[key] = why
            return why
    if submodules_initialized(co):
        why = "it has initialized submodules, whose config the reaper does not run git under"
        _REFUSED[key] = why
        return why
    holder = tempfile.TemporaryDirectory(prefix="lane-reaper-git-")
    gitdir = Path(holder.name)
    real = co / ".git"
    try:
        (gitdir / "config").write_text(_config_text([*keys, ("core.bare", "false")]),
                                       encoding="utf-8")
        head = os.open(real / "HEAD", os.O_RDONLY | os.O_NOFOLLOW)
        try:
            data = os.read(head, 4096)
        finally:
            os.close(head)
        (gitdir / "HEAD").write_bytes(data)
        for name in GITDIR_LINKS:
            if os.path.lexists(real / name):
                os.symlink(real / name, gitdir / name)
    except OSError as exc:
        holder.cleanup()
        why = f"its git state cannot be read ({exc})"
        _REFUSED[key] = why
        return why
    _SNAPSHOTS[key] = Snapshot(keys, gitdir, holder)
    return None


def snapshot_value(co: Path, name: str) -> str | None:
    """The last value the clone's snapshot sets for `name`, or None."""
    snap = _SNAPSHOTS.get(os.path.realpath(co))
    if snap is None:
        return None
    found = None
    for key, value in snap.keys:
        if key.lower() == name.lower():
            found = value
    return found


def git(path: Path, *args: str, timeout: float = 600, stdin: str | None = None) -> tuple[int, str]:
    """Git in a clone, through its private gitdir. A clone without a snapshot is refused."""
    snap = _SNAPSHOTS.get(os.path.realpath(path))
    if snap is None:
        return 125, ""
    return run(git_argv("-C", str(path), *args), timeout=timeout, stdin=stdin,
               env_extra={"GIT_DIR": str(snap.gitdir), "GIT_WORK_TREE": str(path)})


def untrusted_config(co: Path) -> str | None:
    """Why git must not run in this clone, or None after taking its snapshot.

    Reading config runs nothing; only the keys decide whether git may then be
    run in this clone at all, and every later git command reads the snapshot.
    """
    return snapshot_clone(co)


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
    """One system-wide `lsof` snapshot, queried by path prefix.

    Each open file keeps the process and descriptor that hold it, so a check
    can leave out exactly one descriptor of its own and nothing else.
    """

    def __init__(self) -> None:
        exe = os.environ.get("PULP_REAPER_LSOF", "lsof")
        if shutil.which(exe) is None and not os.path.isfile(exe):
            raise InstrumentUnavailable(f"{exe} not found")
        try:
            p = subprocess.run([exe, "-nP", "-w", "-F", "pfn"], capture_output=True,
                               text=True, encoding="utf-8", timeout=600)
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise InstrumentUnavailable(f"lsof failed: {exc}") from exc
        # An unsuccessful listing may be partial: it can omit exactly the busy
        # checkout, and the self-listing control below cannot tell.
        if p.returncode != 0:
            raise InstrumentUnavailable(f"lsof exited {p.returncode}")
        pids: set[int] = set()
        records: list[tuple[str, int | None, str | None]] = []
        pid: int | None = None
        fd: str | None = None
        for line in p.stdout.splitlines():
            if line.startswith("p") and line[1:].isdigit():
                pid, fd = int(line[1:]), None
                pids.add(pid)
            elif line.startswith("f"):
                fd = line[1:]
            elif line.startswith("n/"):
                # A name with no descriptor before it is never anyone's own handle.
                records.append((line[1:], pid, fd))
                fd = None
        # Control: lsof must list this very process. A listing that omits it
        # is blind (permissions, a stub, a truncated run), and an empty answer
        # from a blind instrument must not read as "nothing is running".
        if os.getpid() not in pids:
            raise InstrumentUnavailable("lsof output does not include this process")
        self.records = sorted(records, key=lambda r: r[0])
        self.paths = [r[0] for r in self.records]

    def busy(self, target: Path, ignore: frozenset = frozenset()) -> bool:
        """True when any open file lies at or under target.

        `ignore` holds (pid, fd) pairs that are left out: only a caller's own
        descriptor, never a whole process.
        """
        records = getattr(self, "records", None)
        if records is None:
            records = [(path, None, None) for path in sorted(self.paths)]
        names = [r[0] for r in records]
        for t in {str(target), os.path.realpath(target)}:
            i = bisect.bisect_left(names, t)
            while i < len(names) and names[i].startswith(t):
                path, pid, fd = records[i]
                if (path == t or path[len(t)] == "/") and (pid, fd) not in ignore:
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
                data = json.loads(cache_file.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                data = {}
            # Only well-formed terminal rows are kept; anything else is a miss.
            self.disk = {k: v for k, v in data.items()
                         if isinstance(k, str) and isinstance(v, dict) and v.get("state") in ("merged", "closed")
                         and isinstance(v.get("at"), (int, float)) and math.isfinite(v["at"])} \
                if isinstance(data, dict) else {}

    def _fetch(self, owner: str, repo: str, sha: str) -> tuple[list | None, str]:
        env_name = PROVIDERS.get(owner.lower())
        if env_name is None:
            return None, f"no PR provider for owner {owner}"
        exe = os.environ.get(env_name, PROVIDER_DEFAULTS[env_name])
        if shutil.which(exe) is None and not os.path.isfile(exe):
            return None, f"{exe} not found"
        self.calls += 1
        rc, out = run([exe, "api", f"repos/{owner}/{repo}/commits/{sha}/pulls"], timeout=120)
        try:
            prs = json.loads(out)
        except ValueError:
            prs = None
        if rc != 0 or not isinstance(prs, list) or not all(isinstance(pr, dict) for pr in prs):
            return None, f"{exe} api failed or returned an unexpected payload (rc={rc})"
        return prs, "api"

    def lookup(self, owner: str, repo: str, sha: str, default_branch: str | None = None) -> tuple[str, str]:
        """Return (state, detail); state is merged|closed|open|none|error.

        `merged` means merged into `default_branch`. A PR merged into any other
        branch, or into a default branch that is not known, reads as `closed`,
        because its commits are not known to be in the default branch.
        """
        key = f"{owner}/{repo}@{sha}@{default_branch or ''}".lower()
        if key in self.mem:
            return self.mem[key], "cached"
        hit = self.disk.get(key)
        if hit and self.ttl and time.time() - hit.get("at", 0) < self.ttl:
            self.mem[key] = hit["state"]
            return hit["state"], "cached"
        prs, detail = self._fetch(owner, repo, sha)
        if prs is None:
            return "error", detail
        state = "none"
        for pr in prs:
            if pr.get("state") == "open":
                state = "open"
                break
            base = (pr.get("base") or {}).get("ref") if isinstance(pr.get("base"), dict) else None
            if pr.get("merged_at") and default_branch is not None and base == default_branch:
                state = "merged"
            elif pr.get("state") == "closed" and state != "merged":
                state = "closed"
        self.mem[key] = state
        if self.ttl and state in ("merged", "closed"):
            self.disk[key] = {"state": state, "at": time.time()}
        return state, "api"

    def merged_head(self, owner: str, repo: str, sha: str, default_branch: str | None) -> tuple[bool, str]:
        """True only when a PR whose head is exactly `sha` merged into the known default branch."""
        if not default_branch:
            return False, "the remote's default branch is unknown"
        prs, detail = self._fetch(owner, repo, sha)
        if prs is None:
            return False, detail
        for pr in prs:
            head = pr.get("head") if isinstance(pr.get("head"), dict) else {}
            base = pr.get("base") if isinstance(pr.get("base"), dict) else {}
            if pr.get("merged_at") and base.get("ref") == default_branch and head.get("sha") == sha:
                return True, "the head of a merged PR"
        return False, "not the head of a PR merged into the default branch"

    def save(self) -> None:
        if not self.cache_file or not self.ttl:
            return
        tmp = None
        try:
            self.cache_file.parent.mkdir(parents=True, exist_ok=True)
            # A new, exclusively created file: a link or file planted at a
            # predictable name is never opened, truncated or followed.
            fd, tmp = tempfile.mkstemp(prefix=".pr-states-", dir=self.cache_file.parent)
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                json.dump(self.disk, f)
            os.replace(tmp, self.cache_file)
            tmp = None
        except OSError:
            pass
        finally:
            if tmp is not None:
                try:
                    os.unlink(tmp)
                except OSError:
                    pass


# ---------------------------------------------------------------------------
# Filesystem measurements
# ---------------------------------------------------------------------------

def find_pattern(path: str) -> str:
    """A literal path for find's -path, with its glob characters escaped."""
    return re.sub(r"([\\*?\[\]])", r"\\\1", path)


def listing(d: "Path | int") -> frozenset | None:
    """(name, inode) for every entry of a directory, by path or open fd; None if unreadable."""
    try:
        with os.scandir(d) as it:
            return frozenset((e.name, e.inode()) for e in it)
    except OSError:
        return None


# Files up to this size have their contents hashed into a target's digest.
DIGEST_CONTENT_BYTES = 64 * 1024


def tree_digest(path: Path) -> str | None:
    """A digest binding every descendant, links not followed.

    Each entry contributes its name, type, size, inode, modification time and
    change time. Every write, and every attempt to put a modification time
    back, sets the change time, which no user can set, so a same-length
    rewrite with its old modification time restored still changes the digest.
    Regular files up to DIGEST_CONTENT_BYTES also contribute their contents.
    The walk root's own times are not part of it, so renaming the root leaves
    the digest unchanged. None when any part cannot be read, so an unreadable
    tree never matches.
    """
    h = hashlib.sha256()
    problems: list[OSError] = []
    for dirpath, dirs, files in os.walk(path, followlinks=False, onerror=problems.append):
        dirs.sort()
        for name in sorted(dirs + files):
            full = os.path.join(dirpath, name)
            try:
                st = os.lstat(full)
            except OSError:
                return None
            rel = os.path.relpath(full, path)
            h.update(f"{rel}\0{st.st_mode}\0{st.st_size}\0{st.st_ino}\0{st.st_mtime_ns}"
                     f"\0{st.st_ctime_ns}\n".encode())
            if stat.S_ISREG(st.st_mode) and st.st_size <= DIGEST_CONTENT_BYTES:
                try:
                    fd = os.open(full, os.O_RDONLY | os.O_NOFOLLOW | getattr(os, "O_NONBLOCK", 0))
                    try:
                        data = os.read(fd, DIGEST_CONTENT_BYTES + 1)
                    finally:
                        os.close(fd)
                except OSError:
                    return None
                h.update(hashlib.sha256(data).digest())
    return None if problems else h.hexdigest()


def modified_since(path: Path, cutoff: float, own: dict[str, frozenset] | None = None) -> bool | None:
    """True when anything under path is newer than cutoff; None if unknown.

    `own` maps directories this pass removed an entry from to the entries they
    must hold now. Such a directory's own time is not read, because the removal
    moved it; instead any entry added, removed or replaced there since counts as
    activity, so an outside change is never absorbed as the pass's own.
    """
    stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(cutoff))
    real = os.path.realpath(path)
    mine = {d: e for d, e in (own or {}).items() if d == real or d.startswith(real + os.sep)}
    excluded: list[str] = []
    for d in sorted(mine):
        excluded += ["!", "-path", find_pattern(d)]
    try:
        p = subprocess.run(["find", real, "-newermt", stamp, *excluded, "-print", "-quit"],
                           capture_output=True, text=True, encoding="utf-8", timeout=1800)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if p.stdout.strip():
        return True
    if p.returncode != 0:
        return None
    for d, expected in mine.items():
        now = listing(Path(d))
        if now is None:
            return None
        if now != expected:
            return True
    return False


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


def find_checkouts(root: Path, max_depth: int = 3) -> list[Path]:
    """Directories holding a `.git`, not descending into a checkout."""
    found: list[Path] = []

    def walk(d: Path, depth: int) -> None:
        for e in sorted(safe_scandir(d), key=lambda e: e.name):
            if e.is_symlink() or not e.is_dir(follow_symlinks=False):
                continue
            p = Path(e.path)
            if e.name.startswith(REAPING_PREFIX):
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
    parent_ident: tuple[int, int, int] | None = None
    digest: str | None = None   # tree_digest(): every descendant's identity, times and small contents


@dataclass
class Context:
    root: Path
    live: LiveFiles
    prs: PrStates
    idle_cutoff: float
    lane_cutoff: float
    # Directories this pass removed an entry from, with the entries (name,
    # inode) they must hold afterwards; any other namespace change is activity.
    own: dict[str, frozenset] = field(default_factory=dict)
    # Live remote listings for this context, by canonical URL.
    remotes: dict[str, "Remote | str"] = field(default_factory=dict)


def keep_marked(path: Path) -> bool:
    # Any entry with the name counts, a link or a dangling link included.
    return os.path.lexists(path / KEEP_MARKER)


def enrolled(path: Path) -> bool:
    """True only for a regular `.reaper-disposable` file, never a link to one."""
    try:
        return stat.S_ISREG(os.lstat(path / DISPOSABLE_MARKER).st_mode)
    except OSError:
        return False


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
    rc, out = git(co, "status", "--porcelain", "--untracked-files=no", "--ignore-submodules=all")
    return rc == 0 and not out.strip()


def is_tracked(co: Path, name: str) -> bool:
    rc, out = git(co, "ls-files", "--", name)
    return rc != 0 or bool(out.strip())


def origin_url(co: Path) -> str | None:
    # The configured value from the snapshot, never `git remote get-url`,
    # which applies insteadOf.
    url = snapshot_value(co, "remote.origin.url")
    return url.strip() if url and url.strip() else None


@dataclass
class Remote:
    """What the canonical GitHub remote reports right now."""
    owner: str
    repo: str
    default: str | None
    default_sha: str | None
    tips: set


def canonical_url(owner: str, repo: str) -> str:
    return f"git@github.com:{owner}/{repo}.git"


def remote_state(co: Path, ctx: Context) -> "Remote | str":
    """The clone's GitHub remote, listed live under trusted config; or why not.

    Only the owner and repository are read from the clone. The listing goes to
    the canonical URL built from them, run outside the clone so none of its
    config (URL rewrites, ssh commands) applies, and only for owners the reaper
    has a PR provider for.
    """
    url = origin_url(co)
    parsed = parse_remote(url) if url else None
    if parsed is None:
        return "origin is not a recognised GitHub remote"
    if parsed[0].lower() not in PROVIDERS:
        return f"no PR provider for owner {parsed[0]}"
    canon = canonical_url(*parsed)
    if canon in ctx.remotes:
        return ctx.remotes[canon]
    with tempfile.TemporaryDirectory(prefix="lane-reaper-ls-") as empty:
        rc, out = run(git_argv("ls-remote", "--symref", canon), cwd=empty, timeout=120)
    default = default_sha = None
    tips: set[str] = set()
    for line in out.splitlines() if rc == 0 else []:
        parts = line.split("\t")
        if line.startswith("ref: ") and len(parts) == 2 and parts[1] == "HEAD":
            if parts[0].startswith("ref: refs/heads/"):
                default = parts[0][len("ref: refs/heads/"):]
        elif len(parts) == 2 and is_object_id(parts[0]):
            tips.add(parts[0])
            if parts[1] == "HEAD":
                default_sha = parts[0]
    if rc != 0 or not tips:
        result: "Remote | str" = "the remote could not be listed"
    elif default is None or default_sha is None:
        result = "the remote's default branch is unknown"
    else:
        result = Remote(parsed[0], parsed[1], default, default_sha, tips)
    ctx.remotes[canon] = result
    return result


_OBJECT_ID = re.compile(r"[0-9a-f]{40}|[0-9a-f]{64}")


def is_object_id(value: str) -> bool:
    """A full SHA-1 (40) or SHA-256 (64) object ID, lowercase; never 41 to 63."""
    return _OBJECT_ID.fullmatch(value) is not None


def present_commit(co: Path, sha: str) -> bool:
    return git(co, "cat-file", "-e", f"{sha}^{{commit}}")[0] == 0


def merged_state(co: Path, ctx: Context, allow_closed: bool = True) -> tuple[bool, str]:
    """HEAD is in the remote's live default branch, or its PR merged into it (or closed)."""
    rc, head = git(co, "rev-parse", "HEAD")
    head = head.strip()
    if rc != 0 or not head:
        return False, "HEAD unreadable"
    remote = remote_state(co, ctx)
    if isinstance(remote, str):
        return False, remote
    if present_commit(co, remote.default_sha) and \
            git(co, "merge-base", "--is-ancestor", head, remote.default_sha)[0] == 0:
        return True, f"HEAD is in the remote's {remote.default}"
    state, detail = ctx.prs.lookup(remote.owner, remote.repo, head, remote.default)
    if state == "merged" or (state == "closed" and allow_closed):
        return True, f"PR {state}"
    if state == "closed":
        return False, "PR closed without a merge; only a merged head may take its lane"
    if state == "none":
        return False, "HEAD is not in the default branch and has no PR"
    return False, f"PR state {state}: {detail}"


def durable_copies(co: Path, ctx: Context) -> tuple[bool, str]:
    """Every ref the clone holds has a durable copy on the remote right now.

    Every local ref counts, remote-tracking refs included: a stale tracking ref
    can be the last local copy of history the server deleted. The remote is
    asked (`git ls-remote`), never the local tracking refs. A commit is durable
    when it is reachable from a tip the remote reports now (the tip must be
    present locally to prove it), or when it is exactly the head of a pull
    request merged into the known default branch. An annotated tag is durable
    only when the remote reports that exact tag object.
    """
    live = remote_state(co, ctx)
    if isinstance(live, str):
        return False, live
    remote = live.tips
    default = live.default
    rc, refs = git(co, "for-each-ref", "--format=%(objectname) %(objecttype) %(refname)")
    if rc != 0:
        return False, "local refs unreadable"
    commits: dict[str, str] = {}
    for line in refs.splitlines():
        sha, kind, name = (line.split(" ", 2) + ["", ""])[:3]
        # Only git's own stash is exempt (stash_present() holds the lane for
        # it); any other ref in that namespace needs a durable copy.
        if not name or name == "refs/stash":
            continue
        if kind == "tag":
            if sha not in remote:
                return False, f"{name} is an annotated tag the remote does not hold"
            continue
        commits.setdefault(sha, name)
    rc, head = git(co, "rev-parse", "HEAD")
    if rc != 0 or not head.strip():
        return False, "HEAD unreadable"
    commits.setdefault(head.strip(), "HEAD")
    # The remote tips this clone holds; only those can prove reachability.
    rc, out = git(co, "cat-file", "--batch-check=%(objectname) %(objecttype)",
                  stdin="\n".join(sorted(remote)) + "\n")
    if rc != 0:
        return False, "local objects unreadable"
    present = [ln.split()[0] for ln in out.splitlines()
               if len(ln.split()) == 2 and ln.split()[1] in ("commit", "tag")]
    # One walk: every local commit not reachable from a present remote tip.
    rc, out = git(co, "rev-list", "--stdin", timeout=1800,
                  stdin="\n".join([*sorted(commits), *(f"^{t}" for t in present)]) + "\n")
    if rc != 0:
        return False, "reachability could not be computed"
    unreachable = set(out.split())
    for sha, name in sorted(commits.items(), key=lambda kv: kv[1]):
        if sha not in unreachable:
            continue
        ok, why = ctx.prs.merged_head(live.owner, live.repo, sha, default)
        if not ok:
            return False, f"{name} has no durable copy on the remote ({why})"
    return True, "every ref is on the remote"


UNFINISHED = ("MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "BISECT_LOG", "rebase-merge",
              "rebase-apply", "sequencer")


def unfinished_operation(co: Path) -> str | None:
    gitdir = co / ".git"
    for name in UNFINISHED:
        if os.path.lexists(gitdir / name):
            return name
    return None


def ancestry_override(co: Path) -> str | None:
    """Local metadata that changes which commits git calls ancestors, or None.

    Legacy grafts and a shallow boundary rewrite parentage, and replace refs
    can substitute commits, so a reachability proof made from this clone could
    count work as pushed that the remote does not hold. Such a clone is held.
    """
    gitdir = co / ".git"
    for name, what in (("info/grafts", "legacy grafts"), ("shallow", "a shallow boundary")):
        if os.path.lexists(gitdir / name):
            return f"{what} ({name}) changes local ancestry"
    rc, out = git(co, "for-each-ref", "--format=%(refname)", "refs/replace/")
    if rc != 0:
        return "replace refs cannot be listed"
    if out.strip():
        return f"a replace ref ({out.split()[0]}) changes local ancestry"
    return None


def index_hides_edits(co: Path) -> str | None:
    """A tracked path whose index flags stop status from looking at it, or None.

    `assume-unchanged` (a lowercase tag in `git ls-files -v`) and
    `skip-worktree` (`S`) make status report an edited file as clean, so a
    clean status proves nothing about such a checkout. A sparse checkout sets
    skip-worktree too, and is held the same way.
    """
    rc, out = git(co, "ls-files", "-v", "-z")
    if rc != 0:
        return "the index flags cannot be read"
    for record in (r for r in out.split("\0") if r):
        tag, _, name = record.partition(" ")
        if tag.islower() or tag == "S":
            kind = "skip-worktree" if tag == "S" else "assume-unchanged"
            return f"{name} is marked {kind}, so status cannot see its edits"
    return None


def reserved_inside(path: Path) -> str | None:
    """The first `.reaping-*` entry at any depth under path, links not followed.

    Only an interrupted removal makes such an entry, and only a person may
    delete it, so a tree holding one is never removed. An unreadable directory
    could hide one, so it counts too. `.git` directories are not entered.
    """
    problems: list[OSError] = []
    for dirpath, dirs, files in os.walk(path, followlinks=False, onerror=problems.append):
        for name in sorted(dirs + files):
            if name.startswith(REAPING_PREFIX):
                return os.path.relpath(os.path.join(dirpath, name), path)
        dirs[:] = [d for d in dirs if d != ".git"]
    return f"unreadable: {problems[0].filename}" if problems else None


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
    """True when the worktree lineage registry records an active branch (or it is unknown)."""
    snap = _SNAPSHOTS.get(os.path.realpath(co))
    if snap is None:
        return True
    return any(re.fullmatch(r"branch\..*\.pulpworktreestatus", key.lower()) and value is not None
               and value.split()[-1:] == ["active"] for key, value in snap.keys)


def cmake_build(path: Path) -> bool:
    """True when path holds the CMake cache of a build configured in path itself."""
    cache = path / CMAKE_CACHE
    try:
        st = os.lstat(cache)
        if not stat.S_ISREG(st.st_mode) or st.st_size > 64 * 1024 * 1024:
            return False
        with open(cache, encoding="utf-8", errors="replace") as f:
            for line in f:
                if line.startswith("CMAKE_CACHEFILE_DIR:INTERNAL="):
                    value = line.split("=", 1)[1].rstrip("\r\n")
                    return os.path.realpath(value) == os.path.realpath(path)
    except OSError:
        return False
    return False


def candidates(co: Path) -> list[tuple[str, Path]]:
    """Top-level entries that may be reclaimed: proven build output, or enrolled as disposable.

    A build-named directory that does not prove it is a CMake build tree is
    data, and stays a stray that holds its lane.
    """
    out: list[tuple[str, Path]] = []
    for e in sorted(safe_scandir(co), key=lambda e: e.name):
        if e.name == ".git" or e.name.startswith(REAPING_PREFIX) or e.is_symlink() \
                or not e.is_dir(follow_symlinks=False):
            continue
        p = Path(e.path)
        if matches(e.name, BUILD_PATTERNS) and cmake_build(p):
            out.append(("build", p))
        elif enrolled(p):
            out.append(("artifact", p))
    return out


def status_strays(co: Path, ignored: bool) -> list[str]:
    args = ["status", "--porcelain", "--untracked-files=normal", "--ignore-submodules=all"] + \
        (["--ignored"] if ignored else [])
    rc, out = git(co, *args)
    if rc != 0:
        return ["status failed"]
    known = {p.name for _, p in candidates(co)}
    prefix = "!! " if ignored else "?? "
    strays = []
    for line in out.splitlines():
        if line.startswith(prefix):
            top = line[3:].strip('"').split("/")[0]
            if top not in known:
                strays.append(top)
    return strays


def lane_level_strays(lane_dir: Path, checkouts: list[Path]) -> list[str]:
    """Paths under the lane that lie outside every checkout.

    Wrapper directories that lead to a checkout are walked; anything else
    (notes, scratch files, a directory with no checkout, a `.reaping-*`
    leftover) is retained data.
    """
    ckset = {str(c) for c in checkouts}
    ancestors = {str(a) for c in checkouts for a in c.parents}
    strays: list[str] = []

    def walk(d: Path) -> None:
        for e in safe_scandir(d):
            p = str(Path(e.path))
            if p in ckset:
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
    recent = modified_since(co, ctx.idle_cutoff, ctx.own)
    if recent is None:
        return "idle check could not run"
    if recent:
        return "modified within the idle window"
    if ctx.live.busy(co):
        return "live process under the checkout"
    if hidden := index_hides_edits(co):
        return hidden
    if not tracked_clean(co):
        return "tracked tree is dirty"
    if override := ancestry_override(co):
        return override
    ok, why = merged_state(co, ctx)
    if not ok:
        return why
    return None


def assess_checkout(co: Path, lane: str, lane_dir: Path, ctx: Context) -> list[Item]:
    items: list[Item] = []
    cands = candidates(co)
    if not cands:
        return items
    # An opt-out marker on the checkout, a wrapper above it, the lane or the
    # root holds everything beneath it.
    veto = keep_above(co, ctx)
    # No git command runs in a clone whose own config could make it run a program.
    untrusted = None if veto else untrusted_config(co)
    block = None  # evaluated lazily so a checkout with no candidate costs nothing
    for kind, p in cands:
        item = Item(kind, p, lane, disk_bytes(p), ident=ident(p), cutoff=ctx.idle_cutoff,
                    parent_ident=ident(co))
        if veto:
            item.reasons.append(veto)
        elif untrusted:
            item.reasons.append(untrusted)
        elif is_tracked(co, p.name):
            item.reasons.append("entry holds tracked files")
        elif keep_marked(p):
            item.reasons.append(f"{KEEP_MARKER} present")
        elif (nested := contains_git(p)) is not None:
            item.reasons.append(f"holds a git repository ({nested})")
        elif (left := reserved_inside(p)) is not None:
            item.reasons.append(f"holds a leftover of an interrupted removal ({left})")
        else:
            if block is None:
                block = checkout_gate(co, ctx) or ""
            if block:
                item.reasons.append(block)
        if not item.reasons:
            item.digest = tree_digest(p)
            if item.digest is None:
                item.reasons.append("its contents cannot be read in full")
        item.reclaimable = not item.reasons
        items.append(item)
    return items


def assess_lane(lane_dir: Path, checkouts: list[Path], ctx: Context) -> Item:
    """Item for the whole lane: reclaimable when every guard holds, else the reason."""
    item = Item("lane", lane_dir, lane_dir.name, ident=ident(lane_dir), cutoff=ctx.lane_cutoff,
                parent_ident=ident(ctx.root))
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
        if untrusted := untrusted_config(co):
            item.reasons.append(f"{co.name}: {untrusted}")
            return item
    # A `.reaping-*` entry anywhere a removal can leave one is a person's job first.
    if left := leftovers(sorted({lane_dir, *checkouts}), lane_dir.name):
        item.reasons.append(f"holds a leftover ({os.path.relpath(left[0].path, lane_dir)})")
        return item
    if (nested := reserved_inside(lane_dir)) is not None:
        item.reasons.append(f"holds a leftover of an interrupted removal ({nested})")
        return item
    ckset = {str(c) for c in checkouts}
    hit = contains_git(lane_dir, skip_git_in=ckset)
    if hit is not None:
        item.reasons.append(f"unassessed git repository at {os.path.relpath(hit, lane_dir)}")
        return item
    recent = modified_since(lane_dir, ctx.lane_cutoff, ctx.own)
    if recent is None:
        item.reasons.append("idle check could not run")
        return item
    if recent:
        item.reasons.append("modified within the lane idle window")
        return item
    if ctx.live.busy(lane_dir):
        item.reasons.append("live process under the lane")
        return item
    lane_strays = lane_level_strays(lane_dir, checkouts)
    if lane_strays:
        item.reasons.append(f"untracked data outside any checkout ({lane_strays[0]})")
        return item
    for co in checkouts:
        if keep_above(co, ctx):
            item.reasons.append(f"{keep_above(co, ctx)}")
            return item
        marked = [p.name for _, p in candidates(co) if keep_marked(p)]
        if marked:
            item.reasons.append(f"{co.name}: {KEEP_MARKER} present in {marked[0]}")
            return item
        if owns_linked_worktrees(co):
            item.reasons.append(f"{co.name}: other worktrees were added from this clone")
            return item
        if lineage_active(co):
            item.reasons.append(f"{co.name}: worktree lineage records an active branch")
            return item
        if hidden := index_hides_edits(co):
            item.reasons.append(f"{co.name}: {hidden}")
            return item
        if not tracked_clean(co):
            item.reasons.append(f"{co.name}: tracked tree is dirty")
            return item
        strays = status_strays(co, ignored=False)
        if strays:
            item.reasons.append(f"{co.name}: untracked files outside enrolled dirs ({strays[0]})")
            return item
        ignored = status_strays(co, ignored=True)
        if ignored:
            item.reasons.append(f"{co.name}: git-ignored files outside enrolled dirs ({ignored[0]})")
            return item
        if op := unfinished_operation(co):
            item.reasons.append(f"{co.name}: an unfinished git operation ({op})")
            return item
        if stash_present(co):
            item.reasons.append(f"{co.name}: a stash holds changes")
            return item
        if override := ancestry_override(co):
            item.reasons.append(f"{co.name}: {override}")
            return item
        ok, why = merged_state(co, ctx, allow_closed=False)
        if not ok:
            item.reasons.append(f"{co.name}: {why}")
            return item
        ok, why = durable_copies(co, ctx)
        if not ok:
            item.reasons.append(f"{co.name}: {why}")
            return item
    item.digest = tree_digest(lane_dir)
    if item.digest is None:
        item.reasons.append("its contents cannot be read in full")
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
        return [*leftovers([lane_dir], lane), whole]
    checkouts = [lane_dir] if is_checkout(lane_dir) else find_checkouts(lane_dir)
    whole = assess_lane(lane_dir, checkouts, ctx)
    if whole.reclaimable:
        whole.bytes = disk_bytes(lane_dir)
        return [whole]
    items: list[Item] = leftovers(sorted({lane_dir, *checkouts}), lane)
    for co in checkouts:
        items.extend(assess_checkout(co, lane, lane_dir, ctx))
    items.append(whole)  # always last; non-reclaimable lanes carry the reason
    return items


LEFTOVER_REASON = "left by an interrupted removal; a person must check it and delete it"


def leftovers(dirs: list[Path], lane: str) -> list[Item]:
    """`.reaping-*` entries directly inside each of dirs. They are only ever reported."""
    items = []
    for d in dirs:
        for e in sorted(safe_scandir(d), key=lambda e: e.name):
            if e.name.startswith(REAPING_PREFIX):
                p = Path(e.path)
                it = Item("leftover", p, lane, 0 if e.is_symlink() else disk_bytes(p), ident=ident(p))
                it.reasons.append(LEFTOVER_REASON)
                items.append(it)
    return items


def root_leftover_lane(path: Path) -> str:
    """The lane a root-level `.reaping-<lane>-<pid>-<time>` entry came from, best effort."""
    m = re.fullmatch(re.escape(REAPING_PREFIX) + r"(.+)-\d+-\d+", path.name)
    return m.group(1) if m else path.name


# ---------------------------------------------------------------------------
# Removal
# ---------------------------------------------------------------------------

def under(root: Path, path: Path) -> bool:
    r, p = os.path.realpath(root), os.path.realpath(path.parent)
    return (p == r or p.startswith(r + os.sep)) and os.path.realpath(path) != r


def acting_supported() -> str | None:
    """Why this Python cannot remove a tree safely through an open directory, or None."""
    if os.rename not in os.supports_dir_fd:
        return "os.rename cannot work relative to an open directory here"
    if not getattr(shutil.rmtree, "avoids_symlink_attacks", False):
        return "shutil.rmtree is not safe against symlink attacks here"
    if sys.version_info < (3, 11):
        return "shutil.rmtree(dir_fd=) needs Python 3.11 or newer"
    return None


def keep_above_root(path: Path, root: Path) -> str | None:
    p = path
    while True:
        if keep_marked(p):
            return f"{KEEP_MARKER} present on {p.name or str(p)}"
        if p == root or p.parent == p:
            return None
        p = p.parent


def same(a: os.stat_result, b: tuple[int, int, int] | os.stat_result | None) -> bool:
    if b is None:
        return False
    other = (b.st_dev, b.st_ino) if isinstance(b, os.stat_result) else tuple(b[:2])
    return (a.st_dev, a.st_ino) == other


def remove(item: Item, root: Path, own: dict[str, frozenset] | None = None) -> str:
    """Rename then delete, both through the parent directory the entry was assessed in."""
    p = item.path
    if item.kind == "leftover":
        return "refused: a leftover is never removed by this tool"
    if (why := acting_supported()) is not None:
        return f"refused: {why}"
    if p.is_symlink() or not p.exists():
        return "skipped: path is a symlink or missing"
    if not under(root, p):
        return "refused: path is outside the root"
    if item.kind == "lane" and p.parent.resolve() != root.resolve():
        return "refused: lane is not directly under the root"
    if p.name in ("", ".", "..", ".git") or p.name.startswith(REAPING_PREFIX):
        return "refused: unsafe name"
    if item.kind != "lane" and not is_checkout(p.parent) and p.parent.parent != root:
        return "refused: entry is not directly inside a checkout"
    if item.ident is None or item.parent_ident is None or item.digest is None:
        return "refused: no recorded identity for the entry, its contents or its parent"
    try:
        pfd = os.open(p.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | getattr(os, "O_CLOEXEC", 0))
    except OSError as exc:
        return f"refused: the parent directory cannot be opened ({exc})"
    try:
        return _remove_at(item, root, pfd, own)
    finally:
        os.close(pfd)


def _parent_unchanged(item: Item, pfd: int, exact: bool = False) -> bool:
    """The open parent is still the directory at the path, and the one assessed.

    `exact` also compares its modification time, which only holds until this
    removal renames the entry.
    """
    try:
        held, named = os.fstat(pfd), os.lstat(item.path.parent)
    except OSError:
        return False
    if not (same(held, named) and same(held, item.parent_ident)):
        return False
    return not exact or held.st_mtime_ns == item.parent_ident[2]


def _remove_at(item: Item, root: Path, pfd: int, own: dict[str, frozenset] | None) -> str:
    p = item.path
    if not _parent_unchanged(item, pfd, exact=True):
        return "refused: the parent directory changed since it was assessed"
    try:
        st = os.stat(p.name, dir_fd=pfd, follow_symlinks=False)
    except OSError:
        return "skipped: the entry is gone"
    if not stat.S_ISDIR(st.st_mode) or not same(st, item.ident) or st.st_mtime_ns != item.ident[2]:
        return "refused: the object changed since it was assessed"
    before = listing(pfd)
    if before is None or (p.name, st.st_ino) not in before:
        return "refused: the parent directory cannot be listed"
    tname = f"{REAPING_PREFIX}{p.name}-{os.getpid()}-{time.time_ns()}"
    try:
        os.rename(p.name, tname, src_dir_fd=pfd, dst_dir_fd=pfd)
    except OSError as exc:
        return f"rename failed: {exc}"
    renamed = (before - {(p.name, st.st_ino)}) | {(tname, st.st_ino)}
    target = p.parent / tname
    doubt = _doubt_after_rename(item, root, pfd, tname, target, renamed)
    if doubt:
        return _put_back(item, pfd, tname, doubt, own, before)
    try:
        shutil.rmtree(tname, dir_fd=pfd)
    except OSError as exc:
        return f"renamed to {tname}; delete incomplete: {exc}; it stays for a person to remove"
    if own is not None:
        own[os.path.realpath(p.parent)] = before - {(p.name, st.st_ino)}
    return "removed"


def _doubt_after_rename(item: Item, root: Path, pfd: int, tname: str, target: Path,
                        renamed: frozenset) -> str | None:
    """Any reason to put the entry back, checked after it left its name and before deletion."""
    try:
        st = os.stat(tname, dir_fd=pfd, follow_symlinks=False)
    except OSError:
        return "refused: the renamed entry cannot be read"
    if not stat.S_ISDIR(st.st_mode) or not same(st, item.ident):
        return "refused: renamed path failed verification"
    if keep_marked(target) or keep_above_root(item.path.parent, root):
        return "refused: it changed while it was being removed (a keep marker appeared)"
    if tree_digest(target) != item.digest:
        return "refused: its contents changed since the plan"
    if item.cutoff and modified_since(target, item.cutoff) is not False:
        return "refused: it changed while it was being removed"
    # Activity anywhere in the checkout (or, for a lane, in the lane) holds it.
    scope = target if item.kind == "lane" else item.path.parent
    if item.kind != "lane" and modified_since(scope, item.cutoff,
                                               {os.path.realpath(scope): renamed}) is not False:
        return "refused: the checkout changed while it was being removed"
    try:
        live = LiveFiles()
    except InstrumentUnavailable as exc:
        return f"refused: process listing unavailable after the rename ({exc})"
    # The reaper's own handle on the parent is the only descriptor left out.
    mine = frozenset({(os.getpid(), str(pfd))})
    if live.busy(scope, mine) or live.busy(target, mine) or live.busy(item.path, mine):
        return "refused: a live process appeared while it was being removed"
    # Last, immediately before deletion: the same parent, holding exactly what it should.
    if not _parent_unchanged(item, pfd) or listing(pfd) != renamed:
        return "refused: the parent directory changed while it was being removed"
    return None


def _put_back(item: Item, pfd: int, tname: str, message: str,
              own: dict[str, frozenset] | None, before: frozenset) -> str:
    try:
        os.stat(item.path.name, dir_fd=pfd, follow_symlinks=False)
        return f"{message}; and could not be put back (its name is taken); it stays as {tname}"
    except FileNotFoundError:
        pass
    except OSError as exc:
        return f"{message}; and could not be put back ({exc}); it stays as {tname}"
    try:
        os.rename(tname, item.path.name, src_dir_fd=pfd, dst_dir_fd=pfd)
    except OSError as exc:
        return f"{message}; and could not be put back ({exc}); it stays as {tname}"
    if own is not None:
        own[os.path.realpath(item.path.parent)] = before
    return message


# ---------------------------------------------------------------------------
# Driver
# ---------------------------------------------------------------------------

def shown(text: object) -> str:
    """A path for a terminal or log, escaped so it reads back unambiguously.

    Control and other unprintable characters become `\\xNN` or `\\uNNNN`, and a
    backslash itself becomes `\\\\`, so a name that holds the text `\\x0a` never
    prints the same as one holding a newline.
    """
    out = []
    for c in str(text):
        if c == "\\":
            out.append("\\\\")
        elif c.isprintable():
            out.append(c)
        else:
            out.append(f"\\x{ord(c):02x}" if ord(c) < 256 else f"\\u{ord(c):04x}")
    return "".join(out)


def human(n: int) -> str:
    v = float(n)
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if v < 1024 or unit == "TiB":
            return f"{v:.1f} {unit}" if unit != "B" else f"{int(v)} B"
        v /= 1024
    return str(n)


def build_context(args: argparse.Namespace, live: LiveFiles, prs: PrStates,
                  own: dict[str, frozenset] | None = None) -> Context:
    now = time.time()
    return Context(Path(args.root), live, prs, now - args.idle_hours * 3600,
                   now - args.lane_idle_days * 86400, own if own is not None else {})


def collect(args: argparse.Namespace, ctx: Context) -> list[Item]:
    items: list[Item] = []
    for lane_dir in lane_dirs(ctx.root):
        if args.lane and lane_dir.name not in args.lane:
            continue
        items.extend(assess_lane_tree(lane_dir, ctx))
    # Root-level leftovers (an interrupted whole-lane removal) are reported in
    # every pass, scoped or not; they are never removed.
    for it in leftovers([ctx.root], ""):
        it.lane = root_leftover_lane(it.path)
        items.append(it)
    return items


def plan_id(root: Path, items: list[Item]) -> str:
    """Names the exact set of targets, each bound to the object that was assessed."""
    rows = sorted(f"{i.kind}\0{i.path}\0{i.ident[0]}\0{i.ident[1]}\0{i.ident[2]}\0{i.digest}"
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


def reassess(item: Item, args: argparse.Namespace, root: Path,
             own: dict[str, frozenset]) -> tuple[Item | None, str]:
    """Assess one planned target again from scratch: fresh listing, no cached PR answers."""
    if item.kind == "leftover":
        return None, "a leftover is never removed by this tool"
    try:
        live = LiveFiles()
    except InstrumentUnavailable as exc:
        return None, f"process listing unavailable ({exc})"
    now = time.time()
    ctx = Context(root, live, PrStates(None, 0), now - args.idle_hours * 3600,
                  now - args.lane_idle_days * 86400, own)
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
    if item.ident is None or fresh.ident != item.ident:
        return None, "the object was replaced or changed since the plan"
    if item.digest is None or fresh.digest != item.digest:
        return None, "its contents changed since the plan"
    return fresh, ""


def open_lock(root: Path) -> int:
    """The root's lock file, opened without following a link and without truncating.

    It must be a regular file this user owns with a single link, so a link
    planted at the name can neither be written through nor have its referent
    truncated. Raises OSError otherwise.
    """
    fd = os.open(root / LOCK_NAME, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | getattr(os, "O_CLOEXEC", 0), 0o600)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid() or st.st_nlink != 1:
            raise OSError(f"{LOCK_NAME} is not a plain file this user owns")
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        raise
    return fd


def root_marked(root: Path) -> bool:
    """True only for a regular `.lane-reaper-root` file, never a directory or a link."""
    try:
        return stat.S_ISREG(os.lstat(root / ROOT_MARKER).st_mode)
    except OSError:
        return False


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
    if root.resolve().name != ROOT_NAME and not root_marked(root):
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
        if (why := acting_supported()) is not None:
            print(f"clean_lane_builds: refusing to act: {why}", file=sys.stderr)
            return EXIT_REFUSED
        try:
            lock = open_lock(root)
        except OSError as exc:
            print(f"clean_lane_builds: refusing to act: cannot take the lock on this root ({exc})",
                  file=sys.stderr)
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
    own: dict[str, frozenset] = {}
    ctx = build_context(args, live, prs, own)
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
            fresh, why = reassess(it, args, root, own)
            if fresh is None:
                results[str(it.path)] = f"skipped: {why}"
                continue
            results[str(it.path)] = remove(fresh, root, own)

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
    print(f"clean_lane_builds: {mode}; root {shown(root)}; plan-id {pid}")
    print(f"{'lane':44} {'reclaimable':>12} {'held':>12}")
    for lane, row in sorted(lanes.items(), key=lambda kv: -kv[1]["reclaimable"]):
        if row["reclaimable"] == 0 and row["held"] == 0 and not args.verbose:
            continue
        print(f"{shown(lane):44} {human(row['reclaimable']):>12} {human(row['held']):>12}")
        if args.verbose:
            for e in row["entries"]:
                tag = "RECLAIM" if e["reclaimable"] else "held   "
                why = "; ".join(e["reasons"])
                print(f"    {tag} {e['kind']:8} {human(e['bytes']):>10} {shown(e['path'])} {shown(why)}")
    print(f"TOTAL reclaimable {human(total)}; held {human(held)}; "
          f"PR API calls {prs.calls}")
    # The plan id covers exactly these paths, so they are always listed.
    for it in items:
        if it.reclaimable:
            print(f"  PLAN {it.kind:8} {human(it.bytes):>10} {shown(it.path)}")
    for it in items:
        if it.kind == "leftover":
            print(f"  LEFTOVER {shown(it.path)}: {LEFTOVER_REASON}")
    for path, res in results.items():
        print(f"  {shown(res)}: {shown(path)}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
