"""Shared substrate for repo gate scripts.

`version_bump_check.py`, `compat_sync_check.py`, and `skill_sync_check.py`
all rewrote the same handful of helpers — git range queries, trailer
collection, glob-to-regex translation — and the code carried explicit
"mirrors the other gate" comments that admitted the drift risk.

This module consolidates those helpers. Each gate now imports from
here instead of re-implementing. Pure stdlib; no third-party deps.

Behavior contracts preserved verbatim from the previous in-script
copies:

* ``git_range_trailers(base, head)`` walks every commit in the range
  (not just HEAD) because CI checks out a synthetic merge commit, so
  a bypass trailer on the branch tip would be invisible to a HEAD-only
  scan.
* ``_glob_to_regex`` follows the post-#554 rules: ``**`` matches zero
  or more *segments*, ``*`` stays single-segment, slash boundaries are
  preserved around ``**`` so zero-segment matches don't collapse
  (``tools/cli/**/*.cpp`` does not match ``tools/clicmd.cpp``).
* ``strip_c_comments`` removes ``/* ... */`` blocks and ``//`` line
  comments from C, C++ or JS source before a gate scans it for code, so
  prose in a comment is never read as a call or a symbol.
* ``strip_meta`` drops top-level keys starting with ``_`` and the
  ``$schema`` key — used to keep in-memory config tidy without forcing
  schema-aware callers.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import tempfile
import time
from contextlib import contextmanager
from dataclasses import dataclass, replace
from functools import lru_cache
from pathlib import Path
from typing import BinaryIO, Iterable, Iterator, Literal


_USES_DIFF_LINE_RE = re.compile(r"^\s*(?:-\s*)?uses:\s*\S+(?:\s+#.*)?\s*$")

_GIT_PROBE_TIMEOUT_SECONDS = 10.0
_GIT_PROBE_RUNNER = None


@contextmanager
def git_probe_runner(runner):
    """Apply the caller's Git timeout policy to shared probes."""
    global _GIT_PROBE_RUNNER
    previous = _GIT_PROBE_RUNNER
    _GIT_PROBE_RUNNER = runner
    try:
        yield
    finally:
        _GIT_PROBE_RUNNER = previous


def _run_git(*args, **kwargs):
    if _GIT_PROBE_RUNNER is not None:
        return _GIT_PROBE_RUNNER(*args, **kwargs)
    timeout = kwargs.pop("timeout", _GIT_PROBE_TIMEOUT_SECONDS)
    check = kwargs.get("check", False)
    try:
        return subprocess.run(*args, timeout=timeout, **kwargs)
    except subprocess.TimeoutExpired as expired:
        if check:
            raise subprocess.CalledProcessError(
                124,
                expired.cmd,
                output=expired.output or expired.stdout or "",
                stderr=expired.stderr or "git command timed out",
            ) from expired
        return subprocess.CompletedProcess(
            args[0], 124, stdout=expired.stdout or "", stderr="git command timed out"
        )


_REGULAR_FILE_MODES = {"100644", "100755"}
VERIFIED_PR_AUTHOR_ENV = "PULP_VERIFIED_PR_AUTHOR"
DEPENDABOT_LOGIN = "dependabot[bot]"


def _workflow_raw_paths(base: str, head: str, repo_root: Path | None) -> list[str] | None:
    """Paths of a pure content-modification range, or None for any other shape.

    ``--raw`` carries what a text hunk cannot: file modes, adds, deletes and
    type changes. Every path must be a plain in-place modification of a regular
    workflow file with the same mode on both sides.
    """
    raw = _run_git(
        ["git", "diff", "--no-ext-diff", "--no-renames", "--raw", "-z", f"{base}...{head}"],
        capture_output=True, text=True, encoding="utf-8", cwd=repo_root,
    )
    if raw.returncode != 0:
        return None
    fields = raw.stdout.split("\0")
    paths: list[str] = []
    index = 0
    while index + 1 < len(fields) and fields[index]:
        meta = fields[index].lstrip(":").split()
        path = fields[index + 1]
        if len(meta) != 5 or meta[4] != "M" or meta[0] != meta[1] or meta[0] not in _REGULAR_FILE_MODES:
            return None
        if not path.startswith(".github/workflows/"):
            return None
        paths.append(path)
        index += 2
    return paths or None


def workflow_uses_only_diff(base: str, head: str = "HEAD", *, repo_root: Path | None = None) -> bool:
    """Return true for a workflow-only patch whose changed lines are ``uses:``.

    Every changed path must be a content-only modification with at least one
    changed ``uses:`` line; a mode-only or metadata-only change to any path
    disqualifies the whole range.
    """
    paths = _workflow_raw_paths(base, head, repo_root)
    if paths is None:
        return False
    result = _run_git(
        ["git", "diff", "--no-ext-diff", "--no-renames", "--unified=0", f"{base}...{head}"],
        capture_output=True, text=True, encoding="utf-8", cwd=repo_root,
    )
    if result.returncode != 0:
        return False
    current_path: str | None = None
    changed: set[str] = set()
    for line in result.stdout.splitlines():
        if line.startswith("diff --git "):
            parts = line.split()
            current_path = parts[3][2:] if len(parts) >= 4 and parts[3].startswith("b/") else None
            if current_path is None or not current_path.startswith(".github/workflows/"):
                return False
            continue
        if line.startswith(("+++ ", "--- ")) or not line.startswith(("+", "-")):
            continue
        if not _USES_DIFF_LINE_RE.fullmatch(line[1:]):
            return False
        if current_path is not None:
            changed.add(current_path)
    return changed == set(paths)


def dependabot_uses_only_diff(
    base: str, head: str = "HEAD", *, actor: str | None = None,
    repo_root: Path | None = None,
) -> bool:
    """Allow the workflow-only shape only for a Dependabot-authored range.

    The actor is deliberately not authoritative: merge-group runs and
    maintainer re-runs use a different actor while retaining the commit
    authorship that identifies the Dependabot update. A merge commit is
    structural only when its tree exactly matches ``git merge-tree
    --write-tree`` for its two parents, so an evil merge that rewrites an
    action remains in the authored range and fails closed.
    """
    # Commit author and committer fields are whatever the committer set, so
    # they only narrow the range. Bot provenance itself must come from the
    # authenticated PR author the workflow passes in the environment.
    if os.environ.get(VERIFIED_PR_AUTHOR_ENV) != DEPENDABOT_LOGIN:
        return False
    if not workflow_uses_only_diff(base, head, repo_root=repo_root):
        return False
    commits = _run_git(
        ["git", "rev-list", "--parents", f"{base}..{head}"],
        capture_output=True, text=True, encoding="utf-8", cwd=repo_root,
    )
    if commits.returncode != 0:
        return False
    dependabot_email = "49699333+dependabot[bot]@users.noreply.github.com"
    records = [line.split() for line in commits.stdout.splitlines() if line]
    if not records:
        return False
    for record in records:
        commit = record[0]
        if len(record) > 2:
            if len(record) != 3:
                return False
            expected = _run_git(
                ["git", "merge-tree", "--write-tree", record[1], record[2]],
                capture_output=True, text=True, encoding="utf-8", cwd=repo_root,
            )
            actual = _run_git(
                ["git", "show", "-s", "--format=%T", commit],
                capture_output=True, text=True, encoding="utf-8", cwd=repo_root,
            )
            if expected.returncode != 0 or actual.returncode != 0:
                return False
            expected_lines = expected.stdout.splitlines()
            expected_tree = expected_lines[0].strip() if expected_lines else ""
            if expected_tree != actual.stdout.strip():
                return False
            continue
        author = _run_git(
            ["git", "show", "-s", "--format=%an%x00%ae", commit],
            capture_output=True, text=True, encoding="utf-8", cwd=repo_root,
        )
        if author.returncode != 0:
            return False
        fields = author.stdout.strip().split("\x00", 1)
        if (
            len(fields) != 2
            or fields[0] != "dependabot[bot]"
            or fields[1].lower() != dependabot_email
        ):
            return False
    return True


# ── Git helpers ─────────────────────────────────────────────────────────


GitComparisonStatus = Literal[
    "available", "history_unavailable", "path_absent", "command_failed"
]
GitComparisonMode = Literal["base_tip", "merge_base", "exact_base", "unresolved"]


@dataclass(frozen=True)
class GitComparisonProvenance:
    """Immutable receipt for a read-only comparison against Git history."""

    requested_base: str
    requested_head: str
    source: str
    resolved_base_tip: str | None = None
    resolved_head: str | None = None
    comparison_anchor: str | None = None
    comparison_mode: GitComparisonMode = "unresolved"
    status: GitComparisonStatus = "history_unavailable"
    stderr: str = ""
    path: str | None = None
    content: str | None = None


def _bounded_git_stderr(value: str, limit: int = 512) -> str:
    compact = " ".join(value.strip().split())
    return compact if len(compact) <= limit else compact[: limit - 3] + "..."


def git_comparison_receipt(result: GitComparisonProvenance) -> str:
    """Stable single-line receipt; content is deliberately excluded."""
    material = {
        "requested_base": result.requested_base,
        "requested_head": result.requested_head,
        "source": result.source,
        "resolved_base_tip": result.resolved_base_tip,
        "resolved_head": result.resolved_head,
        "comparison_anchor": result.comparison_anchor,
        "comparison_mode": result.comparison_mode,
        "status": result.status,
        "stderr": result.stderr,
    }
    if result.path is not None:
        material["path"] = result.path
    return json.dumps(material, sort_keys=True, separators=(",", ":"))


def git_comparison_command_failed(
    result: GitComparisonProvenance, stderr: str
) -> GitComparisonProvenance:
    """Return a consistent immutable failure receipt after resolution."""
    return replace(
        result,
        status="command_failed",
        stderr=_bounded_git_stderr(stderr),
        content=None,
    )


def git_comparison_history_unavailable(
    result: GitComparisonProvenance, stderr: str
) -> GitComparisonProvenance:
    """Return a bounded immutable receipt for an incomplete history graph."""
    return replace(
        result,
        status="history_unavailable",
        stderr=_bounded_git_stderr(stderr),
        content=None,
    )


def git_comparison_authority_unavailable(
    result: GitComparisonProvenance, stderr: str
) -> GitComparisonProvenance:
    """Invalidate the requested authority while retaining independently proven HEAD."""
    return replace(
        result,
        resolved_base_tip=None,
        comparison_anchor=None,
        comparison_mode="unresolved",
        status="history_unavailable",
        stderr=_bounded_git_stderr(stderr),
        content=None,
    )


def _git_probe(root: "str | Path", arguments: list[str]) -> subprocess.CompletedProcess[str] | None:
    try:
        return _run_git(
            ["git", *arguments], cwd=str(root), text=True, capture_output=True
        )
    except OSError:
        return None


def resolve_git_comparison(
    root: "str | Path", requested_base: str, requested_head: str = "HEAD", *,
    source: str = "local_ref",
) -> GitComparisonProvenance:
    """Resolve a reproducible base-to-head anchor without mutating the repo."""
    receipt = GitComparisonProvenance(requested_base, requested_head, source)
    head = _git_probe(root, ["rev-parse", "--verify", f"{requested_head}^{{commit}}"])
    if head is None:
        return replace(receipt, status="command_failed", stderr="could not execute git")
    if head.returncode != 0:
        return replace(
            receipt, status="history_unavailable",
            stderr=_bounded_git_stderr(head.stderr),
        )
    head_tip = head.stdout.strip()
    receipt = replace(receipt, resolved_head=head_tip)

    base = _git_probe(root, ["rev-parse", "--verify", f"{requested_base}^{{commit}}"])
    if base is None:
        return replace(receipt, status="command_failed", stderr="could not execute git")
    if base.returncode != 0:
        return replace(
            receipt, status="history_unavailable",
            stderr=_bounded_git_stderr(base.stderr),
        )
    base_tip = base.stdout.strip()
    receipt = replace(receipt, resolved_base_tip=base_tip)

    ancestry = _git_probe(root, ["merge-base", "--is-ancestor", base_tip, head_tip])
    if ancestry is None:
        return replace(receipt, status="command_failed", stderr="could not execute git")
    if ancestry.returncode == 0:
        return replace(
            receipt, comparison_anchor=base_tip, comparison_mode="base_tip",
            status="available", stderr=_bounded_git_stderr(ancestry.stderr),
        )
    if ancestry.returncode != 1:
        return replace(
            receipt, status="command_failed",
            stderr=_bounded_git_stderr(ancestry.stderr),
        )

    merge_base = _git_probe(root, ["merge-base", head_tip, base_tip])
    if merge_base is None:
        return replace(receipt, status="command_failed", stderr="could not execute git")
    anchor = merge_base.stdout.strip()
    if merge_base.returncode != 0 or not anchor:
        return replace(
            receipt, status="history_unavailable",
            stderr=_bounded_git_stderr(merge_base.stderr) or "merge-base unavailable",
        )
    return replace(
        receipt, comparison_anchor=anchor, comparison_mode="merge_base",
        status="available", stderr=_bounded_git_stderr(merge_base.stderr),
    )


def read_git_path(
    root: "str | Path", comparison: GitComparisonProvenance, path: "str | Path"
) -> GitComparisonProvenance:
    """Read a path at a proven anchor, distinguishing absence from bad history."""
    name = Path(path).as_posix()
    result = replace(comparison, path=name, content=None)
    if comparison.status != "available" or comparison.comparison_anchor is None:
        return result
    listed = _git_probe(root, ["ls-tree", "-z", comparison.comparison_anchor, "--", name])
    if listed is None:
        return replace(result, status="command_failed", stderr="could not execute git")
    if listed.returncode != 0:
        return replace(result, status="command_failed", stderr=_bounded_git_stderr(listed.stderr))
    if not listed.stdout:
        return replace(result, status="path_absent", stderr="")
    shown = _git_probe(root, ["show", f"{comparison.comparison_anchor}:{name}"])
    if shown is None:
        return replace(result, status="command_failed", stderr="could not execute git")
    if shown.returncode != 0:
        return replace(result, status="command_failed", stderr=_bounded_git_stderr(shown.stderr))
    return replace(result, status="available", stderr="", content=shown.stdout)


@contextmanager
def git_batch_stdin(request: bytes) -> Iterator[BinaryIO]:
    """Spool Git batch input so Git can stream its reply while reading requests."""
    with tempfile.TemporaryFile(buffering=0) as stream:
        written = stream.write(request)
        if written != len(request):
            raise OSError(f"could not spool Git batch input: wrote {written} of {len(request)} bytes")
        stream.seek(0)
        yield stream


def parse_git_batch_blobs(data: bytes, queries: Iterable[bytes]) -> dict[bytes, bytes]:
    """Return blob payloads after validating one complete reply per request."""
    blobs: dict[bytes, bytes] = {}
    offset = 0
    oid_pattern = rb"[0-9a-f]{40}(?:[0-9a-f]{24})?"
    for query in queries:
        header_end = data.find(b"\n", offset)
        if header_end < 0:
            raise ValueError("missing object header")
        header = data[offset:header_end]
        offset = header_end + 1
        if header == query + b" missing":
            continue
        fields = header.split()
        if len(fields) != 3:
            raise ValueError("invalid object header")
        oid, kind, length = fields
        if (not re.fullmatch(oid_pattern, oid)
                or kind not in {b"blob", b"tree", b"commit", b"tag"}
                or not length.isdigit()):
            raise ValueError("invalid object header")
        if oid != query and re.fullmatch(oid_pattern, query):
            raise ValueError("unexpected object ID")
        end = offset + int(length)
        if data[end:end + 1] != b"\n":
            raise ValueError("invalid object length or terminator")
        if kind == b"blob":
            blobs[query] = data[offset:end]
        offset = end + 1
    if offset != len(data):
        raise ValueError("unexpected trailing bytes")
    return blobs


def commit_blobs(root: "str | Path", rev: str, paths: Iterable[str]) -> dict[str, str]:
    """Each path's text in commit ``rev``, read in one ``git cat-file --batch``.

    A path the commit does not hold, or holds as a non-blob, is left out. A
    pre-push gate reads the pushed commit through this rather than the working
    tree, so an uncommitted edit cannot change its verdict. Raises
    subprocess.CalledProcessError when the batch cannot be read.
    """
    names = [Path(p).as_posix() for p in paths]
    if not names:
        return {}
    queries = [f"{rev}:{name}".encode("utf-8") for name in names]
    command = ["git", "cat-file", "--batch"]
    try:
        with git_batch_stdin(b"\n".join(queries) + b"\n") as stream:
            out = _run_git(
                command, cwd=str(root), stdin=stream, capture_output=True, check=True
            ).stdout
    except OSError as exc:
        raise subprocess.CalledProcessError(1, command, stderr=str(exc)) from exc
    try:
        blobs = parse_git_batch_blobs(out, queries)
    except ValueError as exc:
        raise subprocess.CalledProcessError(
            1, command, stderr=f"invalid git cat-file --batch response: {exc}"
        ) from exc
    return {name: blobs[query].decode("utf-8", errors="replace")
            for name, query in zip(names, queries) if query in blobs}


def repo_root() -> Path:
    out = _run_git(
        ["git", "rev-parse", "--show-toplevel"],
        check=True, capture_output=True, text=True,
    )
    return Path(out.stdout.strip())


def git_diff_names(base: str, head: str) -> list[str]:
    """Files this branch actually changed, via a THREE-dot (merge-base) diff.

    Two-dot ``base..head`` diffs the two *trees*, so it also reports files the branch
    is merely BEHIND ``base`` on (e.g. a long-lived PR whose branch predates other
    merges to main) — falsely attributing unrelated files to the PR and tripping the
    skill-sync / version-bump / compat gates on a busy main. Three-dot ``base...head``
    diffs from ``merge-base(base, head)`` to ``head``, i.e. only what this branch added
    since it diverged. That is what every gate means by "what did this PR touch".
    """
    out = _run_git(
        ["git", "diff", "--name-only", f"{base}...{head}"],
        check=True, capture_output=True, text=True,
    )
    return [line for line in out.stdout.splitlines() if line.strip()]


# git interpret-trailers --parse only returns a message's FINAL trailer block.
# GitHub's merge-queue `SQUASH + COMMIT_MESSAGES` concatenates every branch commit
# body into one squash body and appends a `--------- / Co-authored-by:` block, so
# any bypass trailer (Skill-Update / Version-Bump / Compat-Update / Config-Doc /
# Reference-Lineage / Release / Custom-Bump / Docs-Update / …) that lands mid-body
# is silently dropped in `merge_group` context — green at PR level (intact
# trailers), failing on the queue candidate, so the PR is added then evicted in a
# loop and never merges.
#
# Rescue is deliberately KEY-AGNOSTIC: match every trailer-shaped line in the
# whole body rather than an allowlist. Every gate reads
# `trailers.get("<specific-key>")` and none enumerates the dict, so surfacing
# extra keys is harmless — and, crucially, no bypass trailer (present OR future)
# can ever be silently voided by the squash again. The `^`-anchor + a mandatory
# space after the colon means only genuine trailer lines match: not `http://…`
# URLs, not `## Heading`, not mid-sentence prose.
#
# The scan is matched per line rather than with `re.MULTILINE`, so that lines
# inside a fenced code block can be masked out first (see _fenced_line_indices).
_TRAILER_LINE_RE = re.compile(
    r"^(?P<key>[A-Za-z][A-Za-z0-9]*(?:-[A-Za-z0-9]+)*):[ \t]+(?P<val>\S.*?)[ \t]*$"
)

# A fence opener may carry an info string (```python); a closer is the same
# character, at least as long, and blank after the marker.
_FENCE_RE = re.compile(r"^(?P<marker>`{3,}|~{3,})(?P<rest>.*)$")


def _fenced_line_indices(lines: list[str]) -> set[int]:
    """Line indices enclosed by a CLOSED fenced code block.

    A trailer inside a fence is documentation *about* the trailer syntax, not a
    declaration — a friction report or a guide that shows `Version-Bump: skip`
    in a sample must not grant the bypass it describes.

    An UNCLOSED fence masks nothing. That direction is deliberate: swallowing
    the rest of a body would drop a real bypass trailer, which is exactly the
    silent merge-queue eviction this scan exists to prevent. A missed mask
    costs a prose false positive that still had to be written at column zero;
    a wrong mask costs a PR that can never merge and reports no reason.
    """
    masked: set[int] = set()
    opener: str | None = None
    start = 0
    for index, line in enumerate(lines):
        found = _FENCE_RE.match(line)
        if found is None:
            continue
        marker = found.group("marker")
        if opener is None:
            opener, start = marker, index
        elif marker[0] == opener[0] and len(marker) >= len(opener) and not found.group("rest").strip():
            masked.update(range(start, index + 1))
            opener = None
    return masked


_HEADING_RE = re.compile(r"^(#{1,6})\s+(.*?)\s*#*\s*$")


def markdown_section_lines(text: str) -> dict[str, set[int]]:
    """Heading anchor -> the 0-based lines of its section, subsections included.

    Anchors are GitHub's: lower case, punctuation dropped, spaces as hyphens.
    Lines inside a closed code fence are never headings. Headings that share an
    anchor share an entry.
    """
    lines = text.splitlines()
    fenced = _fenced_line_indices(lines)
    sections: dict[str, set[int]] = {}
    open_sections: list[tuple[int, str]] = []
    for index, line in enumerate(lines):
        found = None if index in fenced else _HEADING_RE.match(line)
        if found is not None:
            level = len(found.group(1))
            open_sections = [item for item in open_sections if item[0] < level]
            anchor = re.sub(r"[^\w\- ]", "", found.group(2).lower()).replace(" ", "-")
            open_sections.append((level, anchor))
        for _, anchor in open_sections:
            sections.setdefault(anchor, set()).add(index)
    return sections


def git_changed_sections(base: str, head: str, path: str) -> tuple[set[str], set[str]] | None:
    """Anchors of a markdown file: those ``base...head`` changed, and all of them.

    A section is changed when a line was added to it at ``head`` or removed from
    it at the merge base, so adding, deleting or renaming a section names it. The
    second set holds every anchor of either side.

    None when the changed lines cannot be told: git failed, the page is not
    UTF-8 text, or the diff shows no lines (a binary file or a mode change). The
    caller must then treat the whole page as changed.
    """
    def git(*arguments: str) -> str:
        return _run_git(["git", *arguments], check=True, capture_output=True,
                        text=True, encoding="utf-8").stdout

    try:
        merge_base = git("merge-base", base, head).strip()
        diff = git("diff", "--no-ext-diff", "--no-color", "--no-renames", "--unified=0",
                   merge_base, head, "--", path)
        # A page that one side does not have is empty there.
        pages = [git("show", f"{revision}:{path}") if git("ls-tree", "--name-only", revision, "--", path) else ""
                 for revision in (merge_base, head)]
    except (OSError, subprocess.SubprocessError, UnicodeError):
        return None
    touched: tuple[set[int], set[int]] = (set(), set())
    for hunk in re.finditer(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@", diff, re.MULTILINE):
        for side, start, count in ((0, hunk[1], hunk[2]), (1, hunk[3], hunk[4])):
            first = int(start) - 1
            touched[side].update(range(first, first + int(count if count is not None else 1)))
    if not any(touched):
        return None
    changed: set[str] = set()
    known: set[str] = set()
    for text, lines in zip(pages, touched):
        for anchor, owned in markdown_section_lines(text).items():
            known.add(anchor)
            if owned & lines:
                changed.add(anchor)
    return changed, known


def _parse_trailer_block(body: str) -> dict[str, list[str]]:
    trailers = _run_git(
        ["git", "interpret-trailers", "--parse"],
        input=body, capture_output=True, text=True,
    )
    result: dict[str, list[str]] = {}
    for line in trailers.stdout.splitlines():
        if ":" not in line:
            continue
        key, _, value = line.partition(":")
        result.setdefault(key.strip().lower(), []).append(value.strip())
    # Rescue trailer-shaped lines a merge-queue squash buried mid-body (see
    # _TRAILER_LINE_RE). Only add values interpret-trailers didn't already
    # capture, so a trailer in the final block isn't double-counted.
    #
    # Indented and `>`-quoted lines never match: the pattern anchors a letter at
    # column zero, so prose that offsets the trailer is already excluded. Fenced
    # blocks are the one quoting form that keeps column zero, so they are masked.
    lines = body.splitlines()
    fenced = _fenced_line_indices(lines)
    for index, line in enumerate(lines):
        if index in fenced:
            continue
        match = _TRAILER_LINE_RE.match(line)
        if match is None:
            continue
        key = match.group("key").strip().lower()
        value = match.group("val").strip()
        values = result.setdefault(key, [])
        if value not in values:
            values.append(value)
    return result


def git_range_trailers(
    base: str, head: str, *, no_merges: bool = False, cwd: "str | Path | None" = None
) -> dict[str, list[str]]:
    """Collect trailers from every commit in ``base..head``, merged.

    CI checks out a synthetic merge commit as HEAD, so a bypass trailer
    on the branch's tip commit wouldn't be seen if we only looked at
    HEAD. Walk the whole range — any commit in the range carries the
    bypass.

    ``no_merges`` (opt-in, default off to preserve every existing caller
    verbatim) drops merge commits from the walk. A caller that treats a
    ``Version-Bump: <surface>=<level>`` value as an AUTHORED release
    *intent* must use it: a "Merge origin/main into <branch>" re-sync
    commit (2+ parents) can carry a stale intent trailer that was never
    meant to declare this range's release, and honoring it would silently
    escalate the version. A PR's real intent lives on its own non-merge
    commits (or the squash commit, which has a single parent), so
    ``--no-merges`` keeps every genuine declaration while excluding the
    re-sync noise.

    ``cwd`` runs the walk in that directory (default: the process cwd), so a
    caller operating on a repo other than its own working directory reads the
    right history.
    """
    cmd = ["git", "log", "--format=%B%x00"]
    if no_merges:
        cmd.append("--no-merges")
    cmd.append(f"{base}..{head}")
    try:
        body = _run_git(
            cmd, check=True, capture_output=True, text=True,
            cwd=str(cwd) if cwd is not None else None,
        ).stdout
    except subprocess.CalledProcessError:
        return {}

    result: dict[str, list[str]] = {}
    for chunk in body.split("\x00"):
        if not chunk.strip():
            continue
        for key, values in _parse_trailer_block(chunk).items():
            result.setdefault(key, []).extend(values)
    return result


def git_commit_trailers(ref: str) -> dict[str, list[str]]:
    """Trailers on the single commit ``ref``. Kept for callers that
    deliberately want only the tip (rare; most gates should use
    ``git_range_trailers`` instead)."""
    try:
        body = _run_git(
            ["git", "log", "-1", "--format=%B", ref],
            check=True, capture_output=True, text=True,
        ).stdout
    except subprocess.CalledProcessError:
        return {}
    return _parse_trailer_block(body)


# ── Bypass-trailer grammars ─────────────────────────────────────────────
#
# One predicate per bypass grammar, so the pre-merge gates, the post-merge
# release tagger and the pre-merge tag predictor all rule on validity the same
# way. A second implementation of a grammar is how a release comes to be
# withheld by a trailer nobody declared: the duplicate matched a line the parse
# above had already excluded, and a withheld tag reports nothing.


_SKIP_VALUE_RE = re.compile(r"^\s*skip\b(?P<rest>.*)$", re.IGNORECASE)
_SKIP_REASON_RE = re.compile(r'reason\s*=\s*"([^"]+)"')


def release_skip_declared(trailers: dict[str, list[str]]) -> bool:
    """True iff ``trailers`` carries a ``Release: skip`` bypass.

    No reason is required — ``Release: skip`` alone is the documented grammar.
    """
    return any(
        _SKIP_VALUE_RE.match(value) for value in trailers.get("release", [])
    )


def version_bump_skip_reason(trailers: dict[str, list[str]]) -> str | None:
    """Reason from a top-level ``Version-Bump: skip reason="..."``, else None.

    Two restrictions are load-bearing and shared by every consumer:

    * Per-surface forms (``Version-Bump: sdk=skip``) do NOT count. Those are
      scoped to the per-surface verdict pipeline and must not silently opt a
      change out of the whole fix/feat-needs-a-release check.
    * The reason must be non-empty. A bare ``Version-Bump: skip``, or
      ``reason=""``, is rejected so the author has to record *why*.
    """
    for value in trailers.get("version-bump", []):
        match = _SKIP_VALUE_RE.match(value.strip())
        if match is None:
            continue
        reason = _SKIP_REASON_RE.search(match.group("rest"))
        if reason and reason.group(1).strip():
            return reason.group(1).strip()
    return None


# ── Config helpers ──────────────────────────────────────────────────────


# One left-to-right pass, as the compiler reads it: whichever opener comes
# first wins, so a `/*` inside a `//` comment opens nothing.
_C_COMMENT = re.compile(r"/\*.*?\*/|//[^\n]*", re.DOTALL)
# The same pass with string and character literals as alternatives, so a
# literal is consumed whole and a `/*` or `//` inside it opens nothing. Raw
# strings (`R"d( ... )d"`) come first because their body may hold quotes.
_C_COMMENT_OR_LITERAL = re.compile(
    r'R"(?P<delim>[^()\\\s"]{0,16})\(.*?\)(?P=delim)"'
    r'|"(?:\\.|[^"\\\n])*"'
    r"|'(?:\\.|[^'\\\n])*'"
    r"|/\*.*?\*/|//[^\n]*",
    re.DOTALL,
)


def strip_c_comments(text: str, *, keep_strings: bool = False) -> str:
    """Remove C/C++/JS comments: ``/* ... */`` blocks and ``//`` to the end
    of the line. By default string literals are not modelled, so ``//`` or
    ``/*`` inside one is removed as a comment too; callers scanning for code
    accept that over-removal. ``keep_strings=True`` skips over literals
    instead, for scans where over-removal would hide a real use (a glob like
    ``"**/*.json"`` otherwise opens a block that swallows the code after it)."""
    if not keep_strings:
        return _C_COMMENT.sub("", text)
    return _C_COMMENT_OR_LITERAL.sub(
        lambda m: "" if m.group(0).startswith("/") else m.group(0), text)


def strip_meta(data):
    """Drop top-level ``_*`` keys and ``$schema`` from a config dict.

    Non-dict input passes through unchanged so callers can chain this
    onto ``json.loads(...)`` without type-guarding first.
    """
    if isinstance(data, dict):
        return {
            k: v for k, v in data.items()
            if not k.startswith("_") and k != "$schema"
        }
    return data


# ── Glob matching ───────────────────────────────────────────────────────


@lru_cache(maxsize=None)
def glob_to_regex(pattern: str) -> "re.Pattern[str]":
    """Translate a gitignore-style glob into an anchored regex.

    Semantics:
        * ``**`` matches zero or more path segments (including zero).
        * ``*``  matches zero or more characters within a single segment.
        * ``?``  matches exactly one character within a single segment.
        * Patterns are anchored at both ends.

    Slash handling around ``**`` (post-#554): when ``**``
    spans zero segments at the join point, the surrounding slashes
    collapse so ``tools/cli/**/*.cpp`` does NOT match
    ``tools/clicmd.cpp``.
    """
    parts = pattern.split("/")
    n = len(parts)

    STARSTAR = object()
    tokens: list = []
    for part in parts:
        if part == "**":
            tokens.append(STARSTAR)
            continue
        seg = ""
        for c in part:
            if c == "*":
                seg += "[^/]*"
            elif c == "?":
                seg += "[^/]"
            else:
                seg += re.escape(c)
        tokens.append(seg)

    out = ""
    for i, tok in enumerate(tokens):
        is_first = i == 0
        is_last = i == n - 1
        if tok is STARSTAR:
            if is_first and is_last:
                out += ".*"
            elif is_first:
                out += "(?:[^/]+/)*"
            elif is_last:
                if out.endswith("/"):
                    out = out[:-1]
                out += "(?:/.*)?"
            else:
                if not out.endswith("/"):
                    out += "/"
                out += "(?:[^/]+/)*"
        else:
            if not is_first:
                if (not out.endswith("/")
                        and not out.endswith(")?")
                        and not out.endswith(")*")):
                    out += "/"
            out += tok

    return re.compile("^" + out + "$")


def glob_match(path: str, pattern: str) -> bool:
    return glob_to_regex(pattern).match(path) is not None


def matches_any(path: str, patterns: Iterable[str]) -> bool:
    p = path.replace("\\", "/").replace(os.sep, "/")
    for pat in patterns:
        if glob_match(p, pat):
            return True
    return False
