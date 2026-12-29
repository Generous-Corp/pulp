#!/usr/bin/env python3
"""Fetch only the Pulp commits named by checked-in GPU provenance evidence."""

from __future__ import annotations

import argparse
import contextlib
import json
import pathlib
import re
import os
import signal
import stat
import subprocess
import time
import tempfile
import sys
from collections.abc import Iterator
from typing import Any

import gpu_contained_process as contained


SHA = re.compile(r"(?<![0-9a-f])(?:[0-9a-f]{64}|[0-9a-f]{40})(?![0-9a-f])")
MAX_COMMITS = 128
# A history fetch reconnecting a shallow checkout takes seconds (p99 45 s over
# 766 gate runs); one hung for 43 min with no output and turned the required
# gate red before any build. All candidate fetches share this budget, so the
# whole hydration stays inside its step's timeout-minutes. Past it a fetch is
# treated exactly like an unfetchable ref: warn, and let the fail-closed
# ancestry checks decide.
FETCH_TIMEOUT_SECONDS = 300


class HydrationError(RuntimeError):
    """Checked-in provenance cannot be materialized safely."""


class ShallowProbeTimeout(HydrationError):
    """The bounded shallow-state probe used its share of the fetch budget."""


def load_object(path: pathlib.Path) -> dict[str, Any]:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise HydrationError(f"cannot read provenance document {path}: {error}") from error
    if not isinstance(value, dict):
        raise HydrationError(f"provenance document is not an object: {path}")
    return value


def required_commits(root: pathlib.Path) -> list[str]:
    handoff = load_object(root / "docs/status/gpu-vellum-handoff.yaml")
    receipt = load_object(
        root / "docs/validation/gpu-probes/m3-a2-real-probes-20260828/receipt.json"
    )
    revisions: set[str] = set()
    for entry in handoff.get("entries", []):
        if not isinstance(entry, dict):
            raise HydrationError("GPU handoff contains a non-object entry")
        for row in entry.get("pulp_paths", []):
            if not isinstance(row, dict):
                raise HydrationError("GPU handoff contains a non-object Pulp path")
            if row.get("repo") != "Generous-Corp/pulp":
                raise HydrationError("GPU handoff Pulp path names a non-Pulp repository")
            revision = row.get("revision")
            if not isinstance(revision, str) or SHA.fullmatch(revision) is None:
                raise HydrationError("GPU handoff Pulp path has an invalid revision")
            revisions.add(revision)
    equivalent_head = receipt.get("verification_equivalent_head")
    if not isinstance(equivalent_head, str) or SHA.fullmatch(equivalent_head) is None:
        raise HydrationError("GPU probe receipt has an invalid verification_equivalent_head")
    revisions.add(equivalent_head)
    if not revisions or len(revisions) > MAX_COMMITS:
        raise HydrationError(
            f"GPU provenance requests {len(revisions)} commits; allowed range is 1..{MAX_COMMITS}"
        )
    return sorted(revisions)


def is_commit(root: pathlib.Path, revision: str) -> bool:
    return subprocess.run(
        ["git", "cat-file", "-e", f"{revision}^{{commit}}"], cwd=root,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode == 0


def event_ref_candidates(event_ref: str, event_sha: str = "") -> list[str]:
    """Fetch sources to try, most exact first, to reconnect this event's history.

    A `pull_request` event names `refs/pull/<n>/merge`, which exists only while
    GitHub holds a computed merge commit for an open, non-conflicting pull
    request. The pull request's `head` ref has no such lifetime and reaches the
    same provenance commits, so it is the fallback rather than a second guess.

    A `merge_group` event names `refs/heads/gh-readonly-queue/<base>/pr-<n>-<sha>`,
    whose lifetime is shorter still: the queue deletes that branch the moment it
    re-forms the batch onto a newer base, while the run holding the old name runs
    on. So the event's head object id is the last candidate. It names the same
    history the ref did, and it stays fetchable once no ref points at it, which
    is why `actions/checkout` fetches the event by object id rather than by name.
    A commit id is only ever appended, never substituted for an exact ref, so a
    reachable ref still decides the fetch.
    """
    candidates = [event_ref]
    merge_ref = re.fullmatch(r"refs/pull/(\d+)/merge", event_ref)
    if merge_ref:
        candidates.append(f"refs/pull/{merge_ref.group(1)}/head")
    if SHA.fullmatch(event_sha) and event_sha not in candidates:
        candidates.append(event_sha)
    return candidates


QUEUE_REF_PREFIX = "refs/heads/gh-readonly-queue/"


def merge_group_gone(candidate: str, output: str) -> bool:
    """True when a fetch failed only because the merge queue deleted its branch.

    GitHub deletes `gh-readonly-queue/...` when it drops or re-forms a merge
    group, while runs started for that group keep going. A missing queue
    branch is therefore a statement about the group's lifetime, not a fetch
    failure: the event commit candidate still reaches the same history. Any
    other ref, and any other error on this ref, stays a fetch failure.
    """
    return candidate.startswith(QUEUE_REF_PREFIX) and "couldn't find remote ref" in output


def offline_git_env() -> dict[str, str]:
    """Git environment that answers from local objects or not at all.

    A blobless partial clone resolves a missing object over the network, so a
    presence probe against an absent commit pays seconds of transport before it
    can report the absence. Verification is a statement about what this
    checkout already holds, so the lazy fetch is refused outright.
    """
    env = dict(os.environ)
    env["GIT_NO_LAZY_FETCH"] = "1"
    return env


def present_commits(root: pathlib.Path, revisions: list[str]) -> set[str]:
    """The subset of `revisions` this checkout already holds as commits.

    One batch call for the whole set: a spawn per revision buys the same answer
    for tens of times the cost, and this runs on every push.

    The revisions reach git from a file, not a pipe. `cat-file --batch-check`
    answers each line before reading the next, so feeding stdin through a pipe
    while reading its stdout depends on neither pipe filling. On macOS a pipe
    can start with a few hundred bytes of buffer and still poll as writable
    when full, so subprocess's blocking write of the next input chunk waited
    on git while git waited on its full stdout: the push hung with both
    processes idle. A file gives git all its input without Python writing
    anything, and the only pipe left is drained by communicate().
    """
    if not revisions:
        return set()
    with tempfile.TemporaryFile(mode="w+") as request:
        request.write("\n".join(revisions) + "\n")
        request.seek(0)
        completed = subprocess.run(
            ["git", "cat-file", "--batch-check=%(objectname) %(objecttype)"],
            cwd=root, stdin=request,
            text=True, capture_output=True, check=False, env=offline_git_env(),
        )
    present = set()
    for line in completed.stdout.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[1] == "commit":
            present.add(parts[0])
    return present


def committer_dates(root: pathlib.Path, revisions: list[str]) -> dict[str, int]:
    """Committer timestamps for revisions this checkout can already read.

    Pass only revisions known to be present: one absent argument makes Git
    reject the whole invocation, which would cost every other row its date.
    """
    if not revisions:
        return {}
    completed = subprocess.run(
        ["git", "log", "--no-walk", "--format=%H %ct", *sorted(revisions)],
        cwd=root, text=True, capture_output=True, check=False,
        env=offline_git_env(),
    )
    dates: dict[str, int] = {}
    for line in completed.stdout.splitlines():
        parts = line.split()
        if len(parts) == 2 and SHA.fullmatch(parts[0]) and parts[1].isdigit():
            dates[parts[0]] = int(parts[1])
    return dates


def shallow_boundaries(root: pathlib.Path) -> list[str]:
    """Commits this checkout treats as parentless grafts.

    The file lives in the COMMON Git directory, so every linked worktree of a
    truncated clone shares one horizon rather than carrying its own.
    """
    completed = subprocess.run(
        ["git", "rev-parse", "--git-common-dir"], cwd=root,
        text=True, capture_output=True, check=False,
    )
    if completed.returncode != 0:
        return []
    common = pathlib.Path(completed.stdout.strip())
    if not common.is_absolute():
        common = root / common
    try:
        content = (common / "shallow").read_text(encoding="utf-8")
    except OSError:
        return []
    return [token for token in content.split() if SHA.fullmatch(token)]


def reachable_commits(root: pathlib.Path) -> set[str]:
    """Every commit reachable from HEAD or from any remote-tracking branch.

    Ancestry against HEAD alone is the wrong question for a push-time check: a
    developer working on a branch cut before a pin landed fails it for every
    such pin, which is ordinary work rather than a defect. What a push needs to
    know is whether a commit will exist on the remote once it lands. HEAD
    covers what is being pushed, the remote-tracking refs cover what is already
    published, and a commit rewritten away before its first push is reachable
    from neither.
    """
    completed = subprocess.run(
        ["git", "rev-list", "HEAD", "--remotes"], cwd=root,
        text=True, capture_output=True, check=False, env=offline_git_env(),
    )
    if completed.returncode != 0:
        detail = (completed.stderr or completed.stdout).strip()
        raise HydrationError(f"cannot enumerate reachable commits: {detail}")
    return set(completed.stdout.split())


def verify(root: pathlib.Path) -> tuple[list[str], list[str], int | None, int | None]:
    """Adjudicate every pinned commit against what this checkout can prove.

    Returns the unpublishable rows, the rows a truncated checkout cannot answer
    for, the graft horizon, and the oldest pinned timestamp. A complete clone
    reports no undecidable rows; a truncated one refuses to call a row broken
    when its own missing history is an equally good explanation.
    """
    revisions = required_commits(root)
    boundaries = shallow_boundaries(root)
    present = present_commits(root, sorted(set(revisions) | set(boundaries)))
    reachable = reachable_commits(root)
    dates = committer_dates(root, sorted(present))
    horizon_dates = [dates[sha] for sha in boundaries if sha in dates]
    horizon = max(horizon_dates) if horizon_dates else None
    pinned_dates = [dates[rev] for rev in revisions if rev in dates]
    oldest = min(pinned_dates) if pinned_dates else None

    suspect = [rev for rev in revisions if rev not in present or rev not in reachable]
    if not suspect:
        return [], [], horizon, oldest
    if not boundaries:
        return suspect, [], horizon, oldest
    if horizon is None:
        # Truncated, with no readable horizon to adjudicate against. Reporting
        # these as broken would invent a finding out of a missing measurement.
        return [], suspect, horizon, oldest
    broken, undecidable = [], []
    for revision in suspect:
        when = dates.get(revision)
        if when is not None and when > horizon:
            broken.append(revision)
        else:
            undecidable.append(revision)
    return broken, undecidable, horizon, oldest


def command_verify(root: pathlib.Path) -> int:
    try:
        broken, undecidable, horizon, oldest = verify(root)
    except HydrationError as error:
        print(f"gpu-provenance-verify: FAIL: {error}", file=sys.stderr)
        return 1
    for revision in undecidable:
        print(
            f"gpu-provenance-verify: SKIP: {revision} is unreachable, and this "
            "checkout is truncated at or after that commit, so a rewritten pin "
            "and history this clone never fetched look identical here",
            file=sys.stderr,
        )
    if horizon is not None and oldest is not None:
        margin = (oldest - horizon) // 86400
        print(
            f"gpu-provenance-verify: horizon margin {margin}d "
            "(oldest pinned commit against this clone's graft boundary)",
            file=sys.stderr,
        )
    if broken:
        for revision in broken:
            print(
                f"gpu-provenance-verify: FAIL: {revision} is pinned by checked-in "
                "GPU provenance but is reachable from neither HEAD nor any "
                "remote-tracking branch, so it will not exist on the remote after "
                "this push; regenerate the ledger against the commit that "
                "replaced it",
                file=sys.stderr,
            )
        return 1
    print(
        f"gpu-provenance-verify: PASS skipped={len(undecidable)} cap={MAX_COMMITS}"
    )
    return 0


def tree_readable(root: pathlib.Path, revision: str) -> bool:
    """True when every tree under `revision` is present in this checkout.

    A commit can resolve while its trees do not: a host mirror attached as an
    object alternate that was mid-sync advertises history the server then leaves
    out of the pack. `is_commit` alone calls that checkout hydrated, and the
    tests that read blobs at the pinned commit fail later with "cannot resolve
    <path>". Listing the trees (not the blobs) is the same read those tests make.
    """
    return subprocess.run(
        ["git", "ls-tree", "-r", "-d", "--name-only", revision], cwd=root,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
        env=offline_git_env(),
    ).returncode == 0


def is_shallow(root: pathlib.Path, timeout: float) -> bool:
    try:
        result = subprocess.run(
            ["git", "rev-parse", "--is-shallow-repository"], cwd=root,
            text=True, encoding="utf-8", capture_output=True, check=True, timeout=timeout,
        )
    except subprocess.TimeoutExpired as error:
        raise ShallowProbeTimeout("could not read the checkout's shallow state") from error
    except (OSError, subprocess.SubprocessError) as error:
        raise HydrationError("could not read the checkout's shallow state") from error
    if result.stdout.strip() not in ("true", "false"):
        raise HydrationError("invalid shallow state")
    return result.stdout.strip() == "true"


def fetch_attempts(
    root: pathlib.Path, event_ref: str, deadline: float,
) -> Iterator[tuple[str, float, list[str]]]:
    """Share the remaining deadline, including checkout probes, across candidates."""
    candidates = event_ref_candidates(event_ref, os.environ.get("GITHUB_SHA", ""))
    for index, candidate in enumerate(candidates):
        count = len(candidates) - index
        started = time.monotonic()
        share = max(0.0, (deadline - started) / count)
        candidate_deadline = started + share
        # A timed-out fetch can already have removed the shallow boundary.
        # Git rejects --unshallow on a complete repository.
        try:
            shallow = share > 0 and is_shallow(
                root, max(0.0, candidate_deadline - time.monotonic())
            )
        except ShallowProbeTimeout as error:
            # A probe is one candidate's work.  Let the next candidate use its
            # newly computed share rather than aborting before its fetch runs.
            print(
                f"gpu-provenance-hydration: WARN: {candidate}: shallow-state "
                f"probe timed out; retrying the next candidate",
                file=sys.stderr,
            )
            continue
        options = ["--unshallow"] if shallow else []
        yield candidate, max(0.0, candidate_deadline - time.monotonic()), options


def run_windows_fetch(
    command: list[str], *, cwd: pathlib.Path, timeout: float,
) -> subprocess.CompletedProcess[str]:
    """A transport may keep Git's output pipes open after the parent exits."""
    reserve = contained.TERMINATION_GRACE_SECONDS + 2 * contained.TERMINATION_FINAL_SECONDS
    if timeout <= reserve:
        raise subprocess.TimeoutExpired(command, timeout)
    deadline = time.monotonic() + timeout - reserve
    operation_error: BaseException | None = None
    try:
        proc = contained.spawn_contained(command, cwd=cwd)
        try:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise subprocess.TimeoutExpired(command, timeout)
            stdout, stderr = proc.communicate(timeout=remaining)
        except BaseException as error:
            operation_error = error
            raise
        finally:
            # Always release the job, including after a normal parent exit.
            # A second, unbounded communicate() would wait on inherited pipes.
            cleanup_error = _fetch_cleanup_error(
                cwd, lambda: contained.terminate_contained(proc)
            )
            if cleanup_error is not None:
                if operation_error is not None:
                    # Failed cleanup must not become an ordinary retryable timeout.
                    cleanup_error = contained.primary_failure(cleanup_error, operation_error)
                raise cleanup_error
    except contained.ProcessTreeTerminationError as error:
        raise HydrationError(f"cannot contain the fetch process tree: {error}") from error
    return subprocess.CompletedProcess(
        command, proc.returncode, stdout.decode("utf-8", "replace"), stderr.decode("utf-8", "replace"),
    )


def group_gone(pid: int, end: float) -> bool:
    while True:
        try:
            os.killpg(pid, 0)
        except ProcessLookupError:
            return True
        except PermissionError:
            if sys.platform != "darwin":
                raise
            if contained.group_is_zombie_only(pid) is True:
                return True
        remaining = end - time.monotonic()
        if remaining <= 0:
            return False
        time.sleep(min(0.02, remaining))


def stop_fetch_group(proc: subprocess.Popen[str], grace: float) -> None:
    """Give the group one interval to release locks and another for final reap."""
    pending: BaseException | None = None
    end = time.monotonic() + grace
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except PermissionError:
        if sys.platform == "darwin" and contained.group_is_zombie_only(proc.pid) is not True:
            pending = PermissionError("cannot inspect Git transport group after EPERM")
    except OSError:
        pass
    except BaseException as error:
        pending = error
    try:
        proc.wait(timeout=grace)
        gone = group_gone(proc.pid, end)
    except (OSError, subprocess.TimeoutExpired):
        gone = False
    except BaseException as error:
        pending = contained.primary_failure(pending, error)
        gone = False
    if not gone:
        end = time.monotonic() + grace
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        except PermissionError as error:
            if sys.platform == "darwin" and contained.group_is_zombie_only(proc.pid) is True:
                gone = True
            elif sys.platform == "darwin":
                pending = contained.primary_failure(
                    pending, PermissionError("cannot inspect Git transport group after EPERM")
                )
            else:
                pending = contained.primary_failure(pending, error)
        except BaseException as error:
            pending = contained.primary_failure(pending, error)
        try:
            proc.wait(timeout=grace)
        except BaseException as first:
            # Preserve an interrupted wait even when the bounded retry fails.
            try:
                proc.wait(timeout=max(0.0, end - time.monotonic()))
            except BaseException as retry:
                failure = HydrationError("could not reap Git after forced termination")
                for cause in (first, retry):
                    failure = contained.primary_failure(failure, cause)
                pending = contained.primary_failure(pending, failure)
            else:
                if not isinstance(first, (OSError, subprocess.TimeoutExpired)) or pending is not None:
                    pending = contained.primary_failure(pending, first)
        try:
            gone = group_gone(proc.pid, end)
        except BaseException as error:
            pending = contained.primary_failure(pending, error)
            gone = False
        if not gone:
            pending = contained.primary_failure(
                pending, HydrationError("Git transport group survived forced termination")
            )
    if pending is not None:
        raise pending


def _read_git_metadata(path: pathlib.Path, *, missing_ok: bool) -> str | None:
    try:
        metadata = path.lstat()
    except FileNotFoundError:
        if missing_ok:
            return None
        raise HydrationError(f"Git metadata is missing: {path}")
    except OSError as error:
        raise HydrationError(f"cannot inspect Git metadata at {path}") from error
    if not stat.S_ISREG(metadata.st_mode):
        if path.name == "commondir":
            raise HydrationError(f"Git common dir metadata is not a regular file: {path}")
        raise HydrationError(f"Git metadata is not a regular file: {path}")
    try:
        raw = path.read_bytes()
    except (OSError, ValueError) as error:
        raise HydrationError(f"cannot read Git metadata at {path}") from error
    try:
        text = raw.decode("utf-8")
    except UnicodeError as error:
        raise HydrationError(f"Git metadata has invalid encoding: {path}") from error
    if "\x00" in text:
        raise HydrationError(f"Git metadata contains NUL: {path}")
    # Spaces are path bytes. Git removes only the trailing line ending.
    return text.removesuffix("\n").removesuffix("\r")


def _require_git_directory(path: pathlib.Path, label: str) -> None:
    try:
        metadata = path.lstat()
    except (FileNotFoundError, OSError) as error:
        raise HydrationError(f"{label} is unavailable: {path}") from error
    if not stat.S_ISDIR(metadata.st_mode):
        raise HydrationError(f"{label} is not a directory: {path}")


def shallow_lock_path(cwd: pathlib.Path) -> pathlib.Path:
    """Locate the shared shallow lock without asking Git to spawn a process."""
    raw_dir = os.environ.get("GIT_DIR", ".git")
    if not raw_dir or "\n" in raw_dir or "\r" in raw_dir:
        raise HydrationError("GIT_DIR metadata is invalid")
    dotgit = cwd / raw_dir
    try:
        dotgit_metadata = dotgit.lstat()
    except (FileNotFoundError, OSError) as error:
        raise HydrationError(f"Git metadata is unavailable: {dotgit}") from error

    linked = stat.S_ISREG(dotgit_metadata.st_mode)
    if stat.S_ISDIR(dotgit_metadata.st_mode):
        gitdir = dotgit
    elif linked:
        marker = _read_git_metadata(dotgit, missing_ok=False) or ""
        raw_gitdir = marker.removeprefix("gitdir: ")
        if raw_gitdir == marker or not raw_gitdir or "\n" in raw_gitdir or "\r" in raw_gitdir:
            raise HydrationError(f"invalid Git dir marker at {dotgit}")
        try:
            # A relative path starts at the marker, including a GIT_DIR file.
            gitdir = (dotgit.parent / raw_gitdir).resolve()
        except (OSError, RuntimeError, ValueError) as error:
            raise HydrationError(f"invalid Git dir marker at {dotgit}") from error
    else:
        raise HydrationError(f"Git metadata is not a directory or regular file: {dotgit}")

    _require_git_directory(gitdir, "Git dir")
    inherited_common = os.environ.get("GIT_COMMON_DIR")
    common_file = gitdir / "commondir"
    if inherited_common is not None:
        if not inherited_common or "\n" in inherited_common or "\r" in inherited_common:
            raise HydrationError("GIT_COMMON_DIR metadata is invalid")
        raw_common = inherited_common
        common_base = cwd
    else:
        raw_common = _read_git_metadata(common_file, missing_ok=True)
        common_base = gitdir
        if raw_common is None:
            worktree_marker = gitdir / "gitdir"
            try:
                worktree_marker.lstat()
            except FileNotFoundError:
                pass
            except OSError as error:
                raise HydrationError(
                    f"cannot inspect linked-worktree metadata at {worktree_marker}"
                ) from error
            else:
                # Validate the marker before rejecting the incomplete linked
                # worktree, so malformed metadata cannot become a valid
                # separate-git-dir fallback.
                _read_git_metadata(worktree_marker, missing_ok=False)
                raise HydrationError(f"Git common dir metadata is missing: {common_file}")
    if raw_common is None:
        common = gitdir
    else:
        if not raw_common or "\n" in raw_common or "\r" in raw_common:
            raise HydrationError(f"Git common dir metadata is invalid: {common_file}")
        try:
            common_path = pathlib.Path(raw_common)
            if not common_path.is_absolute():
                common_path = common_base / common_path
            common = common_path.resolve()
        except (OSError, RuntimeError, ValueError) as error:
            raise HydrationError(
                f"cannot resolve Git common dir metadata at {common_file}"
            ) from error
    _require_git_directory(common, "Git common directory")
    return common / "shallow.lock"


def ensure_shallow_lock_clear(cwd: pathlib.Path) -> None:
    """Refuse a retry when any Git shallow lock survives process reaping."""
    lock = shallow_lock_path(cwd)
    try:
        lock.lstat()
    except FileNotFoundError:
        return
    except OSError as error:
        raise HydrationError(f"cannot verify whether Git lock exists at {lock}") from error
    raise HydrationError(
        f"Git left {lock} after process cleanup; refusing to retry in this checkout"
    )


def _fetch_cleanup_error(cwd: pathlib.Path, stop: Any) -> BaseException | None:
    """Run both checks, preserving an interrupt even if stopping failed."""
    first: BaseException | None = None
    try:
        stop()
    except BaseException as error:
        first = error
    try:
        ensure_shallow_lock_clear(cwd)
    except BaseException as error:
        first = contained.primary_failure(first, error)
    return first


def run_fetch(
    command: list[str], *, cwd: pathlib.Path, timeout: float,
) -> subprocess.CompletedProcess[str]:
    """Give Git time to release shallow.lock before the next candidate."""
    if os.name == "nt":
        return run_windows_fetch(command, cwd=cwd, timeout=timeout)
    # Git's session cannot see cancellation sent to the CI step. Only latch
    # it here: raising from a signal handler can interrupt spawn or cleanup.
    cancelled = 0

    def cancel(signum: int, _frame: object) -> None:
        nonlocal cancelled
        cancelled = cancelled or 128 + signum

    grace = min(1.0, timeout / 10)
    deadline = time.monotonic() + timeout - 2 * grace
    result = None
    old_handlers: dict[int, Any] = {}
    proc: subprocess.Popen[str] | None = None
    operation_error: BaseException | None = None
    cleanup_error: BaseException | None = None
    try:
        for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
            previous = signal.signal(sig, cancel)
            old_handlers[sig] = previous
        # Popen.__exit__ waits without a timeout. Close the pipes separately
        # and let communicate or bounded cancellation reap the leader.
        proc = subprocess.Popen(
            command, cwd=cwd, text=True, encoding="utf-8", start_new_session=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        # communicate retains output across timeouts. Bound the time it
        # spends waiting before it can observe a cancellation.
        while not cancelled:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            try:
                result = proc.communicate(timeout=min(remaining, 0.25))
                break
            except subprocess.TimeoutExpired:
                continue
    except BaseException as error:
        operation_error = error
    finally:
        if proc is not None:
            # A successful leader can still leave a transport descendant.
            for pipe in (proc.stdout, proc.stderr):
                if pipe is not None:
                    try:
                        pipe.close()
                    except BaseException as error:
                        cleanup_error = contained.primary_failure(cleanup_error, error)
            stopped = _fetch_cleanup_error(cwd, lambda: stop_fetch_group(proc, grace))
            if stopped is not None:
                cleanup_error = contained.primary_failure(cleanup_error, stopped)
        for sig, previous in old_handlers.items():
            try:
                signal.signal(sig, previous)
            except BaseException as error:
                cleanup_error = contained.primary_failure(cleanup_error, error)
    if cancelled:
        cancellation = SystemExit(cancelled)
        if operation_error is not None:
            contained.primary_failure(cancellation, operation_error)
        if cleanup_error is not None:
            contained.primary_failure(cancellation, cleanup_error)
            message = f"fetch cleanup failed while preserving cancellation: {cleanup_error}"
            print(f"gpu-provenance-hydration: ERROR: {message}", file=sys.stderr)
        raise cancellation
    if operation_error is not None:
        raise contained.primary_failure(cleanup_error, operation_error)
    if cleanup_error is not None:
        raise cleanup_error
    if result is None:
        raise subprocess.TimeoutExpired(command, timeout)
    return subprocess.CompletedProcess(command, proc.returncode, *result)


def refetch_event_history(root: pathlib.Path, remote: str, deadline: float) -> list[str]:
    """Re-download the event's whole history, ignoring local objects.

    `--refetch` negotiates with no haves, so objects the checkout believes it
    has (and does not) are sent again. Returns the failures, empty on success.
    """
    event_ref = os.environ.get("GITHUB_REF", "")
    if not event_ref.startswith("refs/"):
        return ["no exact GITHUB_REF to refetch"]
    failures: list[str] = []
    for candidate, timeout, options in fetch_attempts(root, event_ref, deadline):
        if timeout <= 0:
            failures.append(f"{candidate}: the {FETCH_TIMEOUT_SECONDS} s refetch budget is spent")
            continue
        command = ["git", "fetch", "--no-tags", "--refetch", *options,
                   remote, f"+{candidate}:refs/pulp-ci/gpu-provenance/event"]
        try:
            completed = run_fetch(command, cwd=root, timeout=timeout)
        except subprocess.TimeoutExpired:
            failures.append(f"{candidate}: refetch did not finish within {timeout:.1f} s")
            continue
        if completed.returncode == 0:
            return []
        failures.append(f"{candidate}: {(completed.stderr or completed.stdout).strip()}")
    return failures


def hydrate(root: pathlib.Path, remote: str) -> tuple[int, int]:
    revisions = required_commits(root)
    missing = [revision for revision in revisions if not is_commit(root, revision)]
    # A warm self-hosted checkout can retain every object while checkout@v5
    # rewrites the shallow boundary. Object presence therefore does not prove
    # ancestry; always reconnect the exact event history when Git says the
    # repository is shallow.
    group_gone = False
    deadline = time.monotonic() + FETCH_TIMEOUT_SECONDS
    if is_shallow(root, FETCH_TIMEOUT_SECONDS):
        event_ref = os.environ.get("GITHUB_REF", "")
        if not event_ref.startswith("refs/"):
            raise HydrationError("shallow checkout lacks an exact GITHUB_REF to hydrate")
        failures = []
        for candidate, timeout, options in fetch_attempts(root, event_ref, deadline):
            if timeout <= 0:
                failures.append(
                    f"{candidate}: not fetched; the {FETCH_TIMEOUT_SECONDS} s fetch budget is spent"
                )
                continue
            command = [
                "git", "fetch", "--no-tags", *options, remote,
                f"+{candidate}:refs/pulp-ci/gpu-provenance/event",
            ]
            try:
                completed = run_fetch(command, cwd=root, timeout=timeout)
            except subprocess.TimeoutExpired:
                failures.append(
                    f"{candidate}: fetch did not finish within {timeout:.1f} s"
                )
                continue
            if completed.returncode == 0:
                break
            output = (completed.stderr or completed.stdout).strip()
            if merge_group_gone(candidate, output):
                group_gone = True
                print(
                    f"::notice::gpu-provenance-hydration: merge group gone: "
                    f"{candidate} was deleted by the merge queue (the group was "
                    "dropped or re-formed); falling back to the event commit"
                )
                continue
            failures.append(f"{candidate}: {output}")
        else:
            # Every candidate was unfetchable. That is a statement about
            # AVAILABILITY, not about the provenance: GitHub deletes
            # refs/pull/<n>/merge the moment a pull request closes, and leaves it
            # absent while it recomputes mergeability after a base-branch push, so
            # a rerun in either window fails here on a repository whose history is
            # otherwise fine. The two checks below are the actual invariants and
            # are themselves fail-closed -- a still-shallow repository cannot walk
            # past its graft, so `merge-base --is-ancestor` reports NOT-an-ancestor
            # rather than a false yes. Report the transport failure and let those
            # adjudicate.
            for failure in failures:
                print(
                    f"gpu-provenance-hydration: WARN: bounded fetch failed: {failure}",
                    file=sys.stderr,
                )
    unresolved = [revision for revision in revisions if not is_commit(root, revision)]
    if unresolved:
        context = (
            "; the merge group this run validated is gone, so its result no "
            "longer gates a merge" if group_gone else ""
        )
        raise HydrationError(
            f"GPU provenance commits remain unresolved: {unresolved}{context}"
        )
    unreadable = [revision for revision in revisions if not tree_readable(root, revision)]
    if unreadable:
        print(
            f"gpu-provenance-hydration: WARN: {len(unreadable)} pinned commit(s) "
            "resolve but their trees are missing; refetching the event history "
            "without local objects",
            file=sys.stderr,
        )
        for failure in refetch_event_history(root, remote, deadline):
            print(f"gpu-provenance-hydration: WARN: refetch failed: {failure}", file=sys.stderr)
        unreadable = [revision for revision in revisions if not tree_readable(root, revision)]
    if unreadable:
        raise HydrationError(f"GPU provenance commits have unreadable trees: {unreadable}")
    non_ancestors = [
        revision for revision in revisions
        if subprocess.run(
            ["git", "merge-base", "--is-ancestor", revision, "HEAD"], cwd=root,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
        ).returncode != 0
    ]
    if non_ancestors:
        raise HydrationError(f"GPU provenance commits are not ancestors of HEAD: {non_ancestors}")
    return len(revisions), len(missing)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=pathlib.Path, default=pathlib.Path(__file__).parents[2])
    parser.add_argument("--remote", default="origin")
    parser.add_argument(
        "--verify-only",
        action="store_true",
        help="adjudicate the pinned commits against local objects and refs; never fetch",
    )
    args = parser.parse_args(argv)
    if args.verify_only:
        return command_verify(args.root.resolve())
    try:
        total, fetched = hydrate(args.root.resolve(), args.remote)
    except HydrationError as error:
        print(f"gpu-provenance-hydration: FAIL: {error}", file=sys.stderr)
        return 1
    print(f"gpu-provenance-hydration: PASS total={total} fetched={fetched} cap={MAX_COMMITS}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
