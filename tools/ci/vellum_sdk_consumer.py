#!/usr/bin/env python3
"""Build Pulp's Vellum SDK consumers against Vellum main's published SDK.

Three subcommands back the `vellum-sdk-consumer` workflow:

resolve
    Find the newest successful "Locked macOS GPU proof" push run on Vellum
    main, download its `vellum-gpu-macos-arm64-evidence-attempt-N` artifact, check the
    SDK archive against the artifact's SHA256SUMS, unpack it, and write a
    receipt naming the run id, head sha, artifact id, archive sha256 and the
    Pulp commit checked. With --skip-if-unchanged or --previous-receipt it
    reports `unchanged` when a green run already checked this Pulp commit
    against Vellum main's head, so a scheduled run can stop early. Any
    lookup, download or digest failure exits non-zero; nothing is guessed.

negative-control
    Prove the lane can see a broken consumer. It takes the compile command of
    one translation unit from the configured build (`ninja -t commands`),
    turns it into a syntax-only compile, and runs it twice: against the SDK as
    published, where it must succeed, and against a copy of the SDK's mirror
    headers with one header renamed, where it must fail naming that header.
    A failure for any other reason is INCONCLUSIVE, never a pass.

labelled-targets
    Name every executable the lane must build so `ctest -L pulp-vellum` has
    something to run: the executables defined under integrations/pulp-vellum*/
    plus those a labelled ctest entry runs, read from the CMake file API
    (`--prepare` before configuring). `--verify` runs after the build and fails
    when any of them, or any labelled test's program, is absent.

Exit codes: 0 success (resolve) or CONFIRMED (negative-control); 1 the lane
did not detect the planted break (NOT CONFIRMED); 2 inconclusive or an error.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from dataclasses import dataclass
from pathlib import Path, PureWindowsPath

VELLUM_REPO = "Generous-Corp/vellum"
GPU_WORKFLOW_NAME = "Locked macOS GPU proof"
# The proof is identified by its workflow file and id, never by its display
# name, which any other workflow in the repository can copy. The id is the one
# the API lists for this path (`repos/Generous-Corp/vellum/actions/workflows`).
GPU_WORKFLOW_PATH = ".github/workflows/gpu-macos.yml"
GPU_WORKFLOW_ID = 318592245
# Vellum adds `-attempt-N` with the run attempt that uploaded it. Runs from
# before that change carry the bare name.
EVIDENCE_ARTIFACT = "vellum-gpu-macos-arm64-evidence"
EVIDENCE_ARTIFACT_RE = re.compile(re.escape(EVIDENCE_ARTIFACT) + r"(?:-attempt-([1-9][0-9]*))?")
ARCHIVE_PREFIX = "vellum-sdk-"
ARCHIVE_SUFFIX = "-darwin-arm64.tar.gz"
RECEIPT_SCHEMA = "pulp.vellum-sdk-consumer.receipt.v1"
RECEIPT_ARTIFACT = "vellum-sdk-consumer-receipt"

CONFIRMED, NOT_CONFIRMED, INCONCLUSIVE = 0, 1, 2


class ResolveError(RuntimeError):
    pass


# --------------------------------------------------------------------------
# resolve


class _DropAuthOnRedirect(urllib.request.HTTPRedirectHandler):
    """Artifact downloads redirect to signed blob storage, which rejects a
    forwarded GitHub Authorization header; never send the token off-host."""

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        new = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new is not None and urllib.parse.urlsplit(newurl).hostname != urllib.parse.urlsplit(req.full_url).hostname:
            new.remove_header("Authorization")
        return new


_OPENER = urllib.request.build_opener(_DropAuthOnRedirect)


def _open_url(request: urllib.request.Request, timeout: int = 300):
    """Open a URL through _OPENER (the auth-dropping redirect handler).

    Goes through urlopen, not _OPENER.open, so this stays a byte-level network
    read and not a text-mode file open for the encoding lint."""
    urllib.request.install_opener(_OPENER)
    return urllib.request.urlopen(request, timeout=timeout)


def _api(path: str, token: str, *, raw: bool = False):
    if not token:
        raise ResolveError("no GitHub token: set GH_TOKEN (artifact downloads need an authenticated token)")
    request = urllib.request.Request(
        f"https://api.github.com/{path}",
        headers={
            "Authorization": f"Bearer {token}",
            "Accept": "application/vnd.github+json",
            "X-GitHub-Api-Version": "2022-11-28",
        },
    )
    try:
        with _open_url(request, timeout=300) as response:
            body = response.read()
    except urllib.error.HTTPError as error:
        raise ResolveError(f"GET {path}: HTTP {error.code} {error.reason}") from error
    except urllib.error.URLError as error:
        raise ResolveError(f"GET {path}: {error.reason}") from error
    return body if raw else json.loads(body)


def newest_evidence(artifacts: list[dict]) -> list[dict]:
    """The evidence artifacts of the newest attempt that uploaded any.

    A failed attempt uploads evidence too, so an older attempt never stands in
    for a newer one, even when the newer one has expired."""
    found = [(int(match.group(1) or 0), artifact) for artifact in artifacts
             if (match := EVIDENCE_ARTIFACT_RE.fullmatch(artifact.get("name") or ""))]
    newest = max((attempt for attempt, _ in found), default=0)
    return [artifact for attempt, artifact in found if attempt == newest]


def pick_run(runs: list[dict]) -> dict:
    """The newest successful push run of the GPU proof on main."""
    candidates = [run for run in runs if _is_usable_run(run)]
    if not candidates:
        raise ResolveError(f"no successful '{GPU_WORKFLOW_NAME}' push run on {VELLUM_REPO} main")
    return max(candidates, key=lambda run: (run.get("created_at") or "", run.get("id") or 0))


# The workflow requests one full API page. Green Vellum pushes may reuse an
# earlier proof and therefore have no evidence artifact, so inspect the whole
# page before declaring that no usable SDK exists.
RUN_SEARCH_LIMIT = 50
# The reuse step annotates the gpu job with "Tree <tree id> was proven by <run
# URL>" (a ::notice::, readable as a check-run annotation) when it skips the
# build. The tree id is the git tree of the run's own commit.
REUSE_SOURCE_RE = re.compile(
    r"Tree ((?:[0-9a-f]{64}|[0-9a-f]{40})) was proven by "
    + re.escape(f"https://github.com/{VELLUM_REPO}/actions/runs/") + r"([1-9][0-9]*)")
GPU_JOB_NAME = "gpu-macos-arm64"
REUSE_CHAIN_MAX_DEPTH = 20


def _is_gpu_workflow(run: dict) -> bool:
    """Whether a run belongs to the canonical GPU proof workflow."""
    return run.get("path") == GPU_WORKFLOW_PATH and run.get("workflow_id") == GPU_WORKFLOW_ID


def _is_usable_run(run: dict) -> bool:
    """Whether a run is an eligible Vellum-main proof source."""
    return (_is_gpu_workflow(run)
            and run.get("event") == "push"
            and run.get("head_branch") == "main"
            and run.get("conclusion") == "success")


MAIN_QUEUE_BRANCH_PREFIX = "gh-readonly-queue/main/"


def _is_usable_reuse_source(run: dict) -> bool:
    """Whether a run a reuse notice names may supply the proof: a main push,
    or the merge-queue run that built the same tree before it reached main.
    Vellum's proof reuses a queue run's evidence when the tree is unchanged,
    so the queue run is the usual source. A pull-request or branch run never
    is: its tree was not admitted to main."""
    if not _is_gpu_workflow(run) or run.get("conclusion") != "success":
        return False
    if run.get("event") == "push":
        return run.get("head_branch") == "main"
    return (run.get("event") == "merge_group"
            and str(run.get("head_branch") or "").startswith(MAIN_QUEUE_BRANCH_PREFIX))


def reuse_source_run(text: bytes | str) -> tuple[str, int] | None:
    """The (tree id, source run id) a reuse notice in annotation or log text
    names. Only a run of this repository counts."""
    payload = text.decode("utf-8", "replace") if isinstance(text, bytes) else text
    match = REUSE_SOURCE_RE.search(payload)
    return (match.group(1), int(match.group(2))) if match else None


def run_tree(run: dict, fetch_tree=None) -> str:
    """The git tree id of a run's head commit: the one the run payload records,
    else the commit's own tree. Unknown refuses."""
    tree = (run.get("head_commit") or {}).get("tree_id")
    if not tree and fetch_tree is not None and run.get("head_sha"):
        tree = fetch_tree(run["head_sha"])
    if not tree:
        raise ResolveError(f"run {run.get('id')}: the tree it built is unknown")
    return str(tree).lower()


def _reuse_chain(run: dict, fetch_artifacts, fetch_run, fetch_reuse_source,
                 *, max_depth: int = REUSE_CHAIN_MAX_DEPTH, fetch_tree=None) -> tuple[dict, dict]:
    """Follow recorded reuse pointers from `run` to a run with a live evidence artifact.

    Every hop must stay on one tree: the notice names the tree of the run that
    reused, and the run it names must have built that same tree. A source that
    built anything else, or whose tree is unknown, is refused."""
    chain = [run["id"]]
    current = run
    for _ in range(max_depth):
        matches = newest_evidence(fetch_artifacts(current))
        live = [a for a in matches if not a.get("expired")]
        if len(live) == 1:
            return current, live[0]
        trail = " -> ".join(map(str, chain))
        notice = fetch_reuse_source(current)
        if notice is None:
            state = "has expired" if matches else "is absent"
            raise ResolveError(f"reuse chain {trail} ends at run {current['id']}, "
                               f"whose '{EVIDENCE_ARTIFACT}' artifact {state}")
        tree, source_id = notice
        tree = tree.lower()
        own = run_tree(current, fetch_tree)
        if own != tree:
            raise ResolveError(f"reuse chain {trail}: run {current['id']} built tree {own}, "
                               f"but its reuse notice names tree {tree}")
        if source_id in chain:
            raise ResolveError(f"reuse chain {trail} -> {source_id} loops")
        chain.append(source_id)
        current = fetch_run(source_id)
        if not _is_usable_reuse_source(current):
            raise ResolveError(f"reuse chain {' -> '.join(map(str, chain))}: run {source_id} "
                               f"is not a successful '{GPU_WORKFLOW_NAME}' main push or "
                               f"main merge-queue run")
        source_tree = run_tree(current, fetch_tree)
        if source_tree != tree:
            raise ResolveError(f"reuse chain {' -> '.join(map(str, chain))}: run {source_id} built tree "
                               f"{source_tree}, not the reused tree {tree}")
    raise ResolveError(f"reuse chain {' -> '.join(map(str, chain))} exceeds {max_depth} runs")


def run_reuse_source(jobs: list[dict], fetch_annotations, fetch_logs) -> tuple[str, int] | None:
    """The source run a reused proof names. The check-run annotations are the
    structured record; the job log is read only when a job has no annotations
    (or they cannot be fetched)."""
    for job in jobs:
        if job.get("name") != GPU_JOB_NAME:
            continue
        try:
            annotations = fetch_annotations(job)
        except ResolveError:
            annotations = []
        for annotation in annotations:
            source_id = reuse_source_run(annotation.get("message") or "")
            if source_id is not None:
                return source_id
        if not annotations:
            source_id = reuse_source_run(fetch_logs(job))
            if source_id is not None:
                return source_id
    return None


def select_run(runs: list[dict], fetch_artifacts, limit: int = RUN_SEARCH_LIMIT,
               fetch_reuse_source=None, fetch_run=None, fetch_tree=None) -> tuple[dict, dict]:
    """The newest successful push run on main that still carries the evidence
    artifact, looking at no more than `limit` runs. A run whose change the
    classifier skipped (for example an observatory-only push) is green but
    builds and uploads nothing, so it is passed over rather than treated as
    the SDK source. `fetch_artifacts(run)` returns that run's artifact list."""
    candidates = sorted(
        (run for run in runs if _is_usable_run(run)),
        key=lambda run: (run.get("created_at") or "", run.get("id") or 0), reverse=True)
    if not candidates:
        raise ResolveError(f"no successful '{GPU_WORKFLOW_NAME}' push run on {VELLUM_REPO} main")
    chain_errors = []
    for run in candidates[:limit]:
        live = [a for a in newest_evidence(fetch_artifacts(run)) if not a.get("expired")]
        if len(live) == 1:
            return run, live[0]
        if fetch_reuse_source is not None and fetch_run is not None:
            try:
                if fetch_reuse_source(run) is not None:
                    return _reuse_chain(run, fetch_artifacts, fetch_run, fetch_reuse_source,
                                        fetch_tree=fetch_tree)
            except ResolveError as error:
                chain_errors.append(str(error))
    detail = f"; first reuse failure: {chain_errors[0]}" if chain_errors else ""
    raise ResolveError(f"none of the newest {min(limit, len(candidates))} successful '{GPU_WORKFLOW_NAME}' "
                       f"runs on {VELLUM_REPO} main has an unexpired '{EVIDENCE_ARTIFACT}' artifact{detail}")


def run_contains_commit(token: str, minimum: str, head: str) -> bool:
    """Whether `head` is `minimum` or descends from it, by Vellum's own history."""
    status = _api(f"repos/{VELLUM_REPO}/compare/{minimum}...{head}", token).get("status")
    return status in ("identical", "ahead")


def pick_artifact(artifacts: list[dict]) -> dict:
    matches = newest_evidence(artifacts)
    if len(matches) != 1:
        raise ResolveError(f"expected one '{EVIDENCE_ARTIFACT}' artifact, found {len(matches)}")
    if matches[0].get("expired"):
        raise ResolveError(f"artifact {matches[0].get('id')} has expired")
    return matches[0]


def verify_archive(directory: Path) -> tuple[Path, str]:
    """The SDK archive in `directory`, checked against SHA256SUMS there."""
    archives = sorted(p for p in directory.iterdir()
                      if p.name.startswith(ARCHIVE_PREFIX) and p.name.endswith(ARCHIVE_SUFFIX))
    if len(archives) != 1:
        raise ResolveError(f"expected one {ARCHIVE_PREFIX}*{ARCHIVE_SUFFIX} in the artifact, found {len(archives)}")
    archive = archives[0]
    sums = directory / "SHA256SUMS"
    if not sums.is_file():
        raise ResolveError("the artifact has no SHA256SUMS")
    expected = None
    for line in sums.read_text(encoding="utf-8").splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[1].lstrip("*") == archive.name:
            expected = parts[0].lower()
    if expected is None:
        raise ResolveError(f"SHA256SUMS does not list {archive.name}")
    actual = hashlib.sha256(archive.read_bytes()).hexdigest()
    if actual != expected:
        raise ResolveError(f"{archive.name}: sha256 {actual} does not match SHA256SUMS {expected}")
    return archive, actual


# The first CPython releases whose tarfile "data" filter resolves links the way
# the OS does (CVE-2025-4517 and its siblings, fixed together in June 2025).
# Older releases expose the same filter, so its presence proves nothing.
PATCHED_TARFILE = {(3, 9): (3, 9, 23), (3, 10): (3, 10, 18), (3, 11): (3, 11, 13),
                   (3, 12): (3, 12, 11), (3, 13): (3, 13, 4)}


def tarfile_filter_patched(version=None) -> bool:
    """Whether this interpreter's tarfile filters carry the CVE-2025-4517 fixes."""
    v = tuple(version or sys.version_info)
    if (v[0], v[1]) > (3, 14):
        return True
    if (v[0], v[1]) == (3, 14):
        # 3.14.0 took the fixes in beta 3; an earlier pre-release is refused.
        level, serial = v[3], v[4]
        return v[2] > 0 or level in ("candidate", "final") or (level == "beta" and serial >= 3)
    minimum = PATCHED_TARFILE.get((v[0], v[1]))
    return minimum is not None and (v[0], v[1], v[2]) >= minimum


def _check_extracted(root: Path) -> None:
    """Refuse an extracted tree that reaches outside <root>, whatever tarfile did.

    Every symlink must resolve inside the root, every entry must be a directory,
    a regular file or a symlink, and every link of a hard-linked file must be
    inside the root (its link count equals the names it has here)."""
    root = root.resolve()
    names: dict[tuple[int, int], int] = {}
    nlinks: dict[tuple[int, int], tuple[int, str]] = {}
    def refuse(error: OSError) -> None:
        raise error  # a directory that cannot be listed is not inspected, so it is not passed

    for directory, dirs, files in os.walk(root, onerror=refuse):
        for name in dirs + files:
            path = Path(directory) / name
            info = path.lstat()
            if stat.S_ISLNK(info.st_mode):
                target = path.resolve()
                if target != root and root not in target.parents:
                    raise ResolveError(f"extracted symlink leaves the destination: {path.relative_to(root)}")
                continue
            if stat.S_ISDIR(info.st_mode):
                continue
            if not stat.S_ISREG(info.st_mode):
                raise ResolveError(f"extracted special file: {path.relative_to(root)}")
            key = (info.st_dev, info.st_ino)
            names[key] = names.get(key, 0) + 1
            nlinks[key] = (info.st_nlink, str(path.relative_to(root)))
    for key, count in names.items():
        nlink, shown = nlinks[key]
        if nlink != count:
            raise ResolveError(f"extracted file {shown} has a hard link outside the destination")


def _clear(destination: Path) -> None:
    """Remove everything under <destination> without following links, making
    each directory listable and writable first so an unreadable one goes too."""
    def unlock(path: Path) -> None:
        if path.is_dir() and not path.is_symlink():
            try:
                os.chmod(path, 0o700)
                children = list(path.iterdir())
            except OSError:
                return
            for child in children:
                unlock(child)

    for entry in list(destination.iterdir()):
        unlock(entry)
        if entry.is_dir() and not entry.is_symlink():
            shutil.rmtree(entry, ignore_errors=True)
        else:
            entry.unlink(missing_ok=True)


def _safe_extract(archive: Path, destination: Path) -> None:
    """Extract <archive> into <destination>, refusing any member or link that leaves it.

    The SDK archive holds only directories, regular files and hard links, so a
    symlink member is refused outright: no member can then be written through
    a link the archive creates, under any spelling or case. A hard link's name
    is relative to the archive root and must stay inside it. Extraction uses
    tarfile's "data" filter, and only on an interpreter whose filter carries
    the CVE-2025-4517 fixes. The extracted tree is then walked again
    (`_check_extracted`), so containment does not rest on tarfile alone; a tree
    that fails the walk, or cannot be walked, is removed.
    """
    root = destination.resolve()

    def inside(path: Path) -> bool:
        return path == root or root in path.parents

    if not callable(getattr(tarfile, "data_filter", None)):
        raise ResolveError("tarfile data filter unavailable; refusing archive extraction")
    if not tarfile_filter_patched():
        raise ResolveError(f"Python {sys.version.split()[0]} predates the tarfile fixes for CVE-2025-4517; "
                           "refusing archive extraction (use 3.9.23, 3.10.18, 3.11.13, 3.12.11, 3.13.4 "
                           "or later)")
    with tarfile.open(archive) as tar:
        for member in tar.getmembers():
            if member.issym():
                raise ResolveError(f"archive holds a symlink, which the SDK never ships: {member.name}")
            target = (destination / member.name).resolve()
            if not inside(target):
                raise ResolveError(f"archive member escapes the destination: {member.name}")
            if member.islnk() and not inside((destination / member.linkname).resolve()):
                raise ResolveError(f"archive link escapes the destination: {member.name}")
        try:
            tar.extractall(destination, filter="data")
        except (tarfile.FilterError, tarfile.ExtractError, OSError) as error:
            _clear(destination)
            raise ResolveError(f"archive extraction rejected: {error}") from error
    try:
        _check_extracted(destination)
    except (ResolveError, OSError) as error:
        _clear(destination)
        if isinstance(error, ResolveError):
            raise
        raise ResolveError(f"extracted tree could not be walked: {error}") from error


def receipt_covers(receipt: dict, vellum_head: str, pulp_sha: str) -> bool:
    """Whether a green run's receipt covers this Vellum head and Pulp commit.

    A pull-request run records its merge commit, so its receipt never covers
    main. A receipt that names no Pulp commit covers nothing.
    """
    return bool(pulp_sha) and receipt.get("pulp_sha") == pulp_sha and receipt.get("vellum_head_sha") == vellum_head


def already_checked(repository: str, workflow: str, vellum_head: str, pulp_sha: str, token: str) -> bool:
    """Whether a green run of `workflow` checked `pulp_sha` against `vellum_head`.

    Only a run that finished green counts, so a red run is retried next time.
    Anything missing (no earlier run, an expired receipt, an unknown Pulp
    commit) returns False and the lane runs in full.
    """
    if not pulp_sha:
        return False
    runs = _api(f"repos/{repository}/actions/workflows/{workflow}/runs"
                f"?status=success&head_sha={pulp_sha}&per_page=10", token)
    for run in runs.get("workflow_runs", []):
        artifacts = _api(f"repos/{repository}/actions/runs/{run['id']}/artifacts", token).get("artifacts", [])
        receipt = [a for a in artifacts if a.get("name") == RECEIPT_ARTIFACT and not a.get("expired")]
        if not receipt:
            continue
        payload = _api(f"repos/{repository}/actions/artifacts/{receipt[0]['id']}/zip", token, raw=True)
        with zipfile.ZipFile(io.BytesIO(payload)) as bundle:
            if "receipt.json" not in bundle.namelist():
                continue
            if receipt_covers(json.loads(bundle.read("receipt.json")), vellum_head, pulp_sha):
                return True
    return False


def resolve(args: argparse.Namespace) -> int:
    token = os.environ.get("GH_TOKEN", "")
    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    try:
        def fetch_artifacts(candidate):
            return _api(f"repos/{VELLUM_REPO}/actions/runs/{candidate['id']}/artifacts", token).get("artifacts", [])

        def fetch_run(run_id):
            return _api(f"repos/{VELLUM_REPO}/actions/runs/{run_id}", token)

        def fetch_tree(sha):
            return (_api(f"repos/{VELLUM_REPO}/git/commits/{sha}", token).get("tree") or {}).get("sha")

        def fetch_reuse_source(candidate):
            jobs = _api(f"repos/{VELLUM_REPO}/actions/runs/{candidate['id']}/jobs?per_page=100",
                        token).get("jobs", [])
            return run_reuse_source(
                jobs,
                lambda job: _api(f"repos/{VELLUM_REPO}/check-runs/{job['id']}/annotations?per_page=100", token),
                lambda job: _api(f"repos/{VELLUM_REPO}/actions/jobs/{job['id']}/logs", token, raw=True))

        if args.run_id:
            # A pinned main push that reused a queue proof has no artifact of
            # its own; its reuse chain is followed with the same workflow and
            # tree checks as automatic selection.
            pinned = fetch_run(args.run_id)
            if not _is_usable_run(pinned):
                raise ResolveError(f"run {args.run_id} is not a successful '{GPU_WORKFLOW_NAME}' push on main")
            candidates = [pinned]
        else:
            candidates = _api(f"repos/{VELLUM_REPO}/actions/workflows/{GPU_WORKFLOW_ID}/runs"
                              "?branch=main&event=push&status=success&per_page=50", token).get("workflow_runs", [])
        run, artifact = select_run(
            candidates,
            fetch_artifacts,
            fetch_reuse_source=fetch_reuse_source,
            fetch_run=fetch_run,
            fetch_tree=fetch_tree,
        )
        head = run["head_sha"]
        minimum = getattr(args, "min_vellum_sha", None)
        if minimum and not run_contains_commit(token, minimum, head):
            raise ResolveError(f"run {run['id']} (head {head}) does not contain required Vellum commit {minimum}")
        pulp_sha = os.environ.get("GITHUB_SHA", "")
        checked = False
        if args.run_id:
            pass  # a pinned run is always checked in full
        elif args.previous_receipt and Path(args.previous_receipt).is_file():
            checked = receipt_covers(json.loads(Path(args.previous_receipt).read_text(encoding="utf-8")),
                                     head, pulp_sha)
        elif args.skip_if_unchanged:
            repository, workflow = args.skip_if_unchanged.split(":", 1)
            checked = already_checked(repository, workflow, head, pulp_sha, token)
        if checked:
            print(f"vellum-sdk-consumer: unchanged; Pulp {pulp_sha} was already checked against Vellum main {head}")
            _write_outputs(args.github_output, {"unchanged": "true", "vellum_head_sha": head})
            return 0
        payload = _api(f"repos/{VELLUM_REPO}/actions/artifacts/{artifact['id']}/zip", token, raw=True)
        evidence = out / "evidence"
        if evidence.exists():
            shutil.rmtree(evidence)
        evidence.mkdir()
        zip_path = out / "evidence.zip"
        zip_path.write_bytes(payload)
        with zipfile.ZipFile(zip_path) as bundle:
            for name in bundle.namelist():
                target = (evidence / name).resolve()
                if evidence.resolve() not in target.parents:
                    raise ResolveError(f"artifact member escapes the destination: {name}")
            bundle.extractall(evidence)
        archive, digest = verify_archive(evidence)
        unpacked = out / "unpacked"
        if unpacked.exists():
            shutil.rmtree(unpacked)
        unpacked.mkdir()
        _safe_extract(archive, unpacked)
        prefix = unpacked / "sdk"
        if not (prefix / "lib/cmake/Vellum/VellumConfig.cmake").is_file():
            raise ResolveError("the unpacked SDK has no lib/cmake/Vellum/VellumConfig.cmake")
    except ResolveError as error:
        print(f"vellum-sdk-consumer: resolve failed: {error}", file=sys.stderr)
        return INCONCLUSIVE
    receipt = {
        "schema": RECEIPT_SCHEMA,
        "vellum_repository": VELLUM_REPO,
        "vellum_run_id": run["id"],
        "vellum_run_url": run.get("html_url"),
        "vellum_head_sha": head,
        "pulp_sha": pulp_sha or None,
        "artifact_id": artifact["id"],
        "archive": archive.name,
        "archive_sha256": digest,
        "min_vellum_sha": minimum,
        "prefix": str(prefix),
    }
    (out / "receipt.json").write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(json.dumps(receipt, indent=2, sort_keys=True))
    _write_outputs(args.github_output, {"unchanged": "false", "vellum_head_sha": head, "prefix": str(prefix)})
    return 0


def _write_outputs(path: str | None, values: dict[str, str]) -> None:
    if path:
        with open(path, "a", encoding="utf-8") as handle:
            for key, value in values.items():
                handle.write(f"{key}={value}\n")


# --------------------------------------------------------------------------
# negative-control


@dataclass
class Compile:
    argv: list[str]


def syntax_only(command: str, source: str) -> Compile:
    """A ninja compile line rewritten as a syntax-only compile of `source`.

    Drops a leading `cmake -E env ...` and compiler launcher (ccache), the
    dependency-file and output flags, and replaces `-c` with -fsyntax-only.
    """
    argv = shlex.split(command)
    if len(argv) >= 3 and argv[0].endswith("cmake") and argv[1:3] == ["-E", "env"]:
        argv = argv[3:]
        while argv and "=" in argv[0] and not argv[0].startswith("-"):
            argv = argv[1:]
    if argv and Path(argv[0]).name in {"ccache", "sccache"}:
        argv = argv[1:]
    out: list[str] = []
    skip = False
    for i, arg in enumerate(argv):
        if skip:
            skip = False
            continue
        if arg in {"-o", "-MF", "-MT", "-MQ"}:
            skip = True
            continue
        if arg in {"-MD", "-MMD"}:
            continue
        if arg == "-c":
            out.append("-fsyntax-only")
            continue
        out.append(arg)
    if not any(a.endswith(source) for a in out):
        raise ValueError(f"the compile command does not compile {source}")
    if "-fsyntax-only" not in out:
        raise ValueError("the compile command has no -c to replace")
    return Compile(out)


def substitute(compile_: Compile, old: str, new: str) -> Compile:
    replaced = []
    hits = 0
    for arg in compile_.argv:
        if arg == old:
            replaced.append(new)
            hits += 1
        elif arg.startswith(("-I", "-isystem")) and arg.endswith(old) and arg not in ("-I", "-isystem"):
            replaced.append(arg[: len(arg) - len(old)] + new)
            hits += 1
        else:
            replaced.append(arg)
    if hits == 0:
        raise ValueError(f"the compile command never includes {old}")
    return Compile(replaced)


def judge(clean_rc: int, broken_rc: int, broken_stderr: str, header: str) -> tuple[int, str]:
    """Verdict on the clean and planted-break compiles."""
    if clean_rc != 0:
        return INCONCLUSIVE, "the unmodified SDK does not compile; the control cannot judge anything"
    if broken_rc == 0:
        return NOT_CONFIRMED, f"the compile still succeeds with {header} renamed; the lane cannot see this break"
    leaf = "/".join(Path(header).parts[1:]) or header
    # clang quotes the header and says "file not found"; gcc leaves it bare.
    wordings = (f"{leaf}' file not found", f"{leaf}: No such file or directory")
    if not any(wording in broken_stderr for wording in wordings):
        return INCONCLUSIVE, f"the planted-break compile failed, but not on a missing {leaf}"
    return CONFIRMED, f"renaming {header} fails the compile: {leaf} is missing"


def negative_control(args: argparse.Namespace) -> int:
    build = Path(args.build_dir)
    mirror_include = Path(args.prefix) / "mirror" / "include"
    header = args.header
    if not (mirror_include / header).is_file():
        print(f"negative-control: INCONCLUSIVE: {mirror_include / header} does not exist", file=sys.stderr)
        return INCONCLUSIVE
    commands = subprocess.run(["ninja", "-C", str(build), "-t", "commands", args.target],
                              capture_output=True, text=True, encoding="utf-8")
    lines = [line for line in commands.stdout.splitlines() if args.source in line and " -c " in f" {line} "]
    if commands.returncode != 0 or len(lines) != 1:
        print(f"negative-control: INCONCLUSIVE: expected one compile of {args.source} in {args.target}, "
              f"found {len(lines)}", file=sys.stderr)
        return INCONCLUSIVE
    try:
        clean = syntax_only(lines[0], args.source)
        with tempfile.TemporaryDirectory(prefix="vellum-sdk-negative-") as scratch:
            broken_include = Path(scratch) / "include"
            shutil.copytree(mirror_include, broken_include, symlinks=True)
            renamed = broken_include / header
            renamed.rename(renamed.with_name(renamed.name + ".renamed-by-negative-control"))
            broken = substitute(clean, str(mirror_include), str(broken_include))
            clean_run = subprocess.run(clean.argv, cwd=build, capture_output=True, text=True, encoding="utf-8")
            broken_run = subprocess.run(broken.argv, cwd=build, capture_output=True, text=True, encoding="utf-8")
    except ValueError as error:
        print(f"negative-control: INCONCLUSIVE: {error}", file=sys.stderr)
        return INCONCLUSIVE
    verdict, reason = judge(clean_run.returncode, broken_run.returncode, broken_run.stderr, header)
    name = {CONFIRMED: "CONFIRMED", NOT_CONFIRMED: "NOT CONFIRMED", INCONCLUSIVE: "INCONCLUSIVE"}[verdict]
    print(f"negative-control: {name}: {reason}")
    if verdict != CONFIRMED:
        print("--- clean compile stderr ---\n" + clean_run.stderr[-4000:], file=sys.stderr)
        print("--- planted-break compile stderr ---\n" + broken_run.stderr[-4000:], file=sys.stderr)
    else:
        first = next((l for l in broken_run.stderr.splitlines()
                      if "file not found" in l or "No such file or directory" in l), "")
        print(f"negative-control: compiler said: {first.strip()}")
    return verdict


# --------------------------------------------------------------------------
# labelled test targets
#
# `ctest -L pulp-vellum` runs only what was built, and a Catch2 executable that
# was never built registers no tests at all (discovery runs after the build),
# so a missing target hides from ctest while a plain add_test() entry fails
# with "no such file". The set to build therefore comes from the CMake target
# graph: every executable defined under integrations/pulp-vellum*/ plus every
# executable a labelled ctest entry runs.

LABEL_REGEX = "pulp-vellum"
INTEGRATION_SOURCE_PREFIX = "integrations/pulp-vellum"
MINIMUM_TARGETS = ("pulp-test-pulp-vellum",)


class LabelError(RuntimeError):
    pass


def prepare_codemodel_query(build_dir: Path) -> Path:
    """Ask CMake to write its codemodel on the next configure."""
    query = build_dir / ".cmake" / "api" / "v1" / "query" / "codemodel-v2"
    query.parent.mkdir(parents=True, exist_ok=True)
    query.touch()
    return query


def checkout_relative(source: str, source_root: str = "") -> str:
    """A target's source directory as a forward-slash path relative to the checkout.

    The file API reports `paths.source` relative to the top source directory in
    some CMake versions and absolute in others, and the separators are native on
    Windows. Absolute values are resolved against the codemodel's source root
    (symlinks resolved on both sides) and fall back to the lexical form when the
    path cannot be made relative.
    """
    text = source.replace("\\", "/")
    if not (text.startswith("/") or PureWindowsPath(source).is_absolute()):
        return text.removeprefix("./")
    if not source_root:
        return text
    for make in (Path, PureWindowsPath):
        try:
            candidates = [(make(source), make(source_root))]
            if make is Path:
                candidates.append((Path(source).resolve(), Path(source_root).resolve()))
            for path, root in candidates:
                try:
                    return path.relative_to(root).as_posix()
                except ValueError:
                    continue
        except OSError:
            continue
    return text


def codemodel_executables(build_dir: Path) -> dict[str, dict]:
    """Executable targets from the CMake file API reply: name -> {source, artifact}."""
    reply = build_dir / ".cmake" / "api" / "v1" / "reply"
    indexes = sorted(reply.glob("index-*.json"))
    if not indexes:
        raise LabelError(f"no CMake file API reply in {reply}; run `--prepare` before configuring")
    index = json.loads(indexes[-1].read_text(encoding="utf-8"))
    model_files = [o["jsonFile"] for o in index.get("objects", []) if o.get("kind") == "codemodel"]
    if not model_files:
        raise LabelError("the CMake file API reply has no codemodel object")
    model = json.loads((reply / model_files[0]).read_text(encoding="utf-8"))
    source_root = (model.get("paths") or {}).get("source", "")
    found: dict[str, dict] = {}
    for configuration in model.get("configurations", []):
        for entry in configuration.get("targets", []):
            target = json.loads((reply / entry["jsonFile"]).read_text(encoding="utf-8"))
            if target.get("type") != "EXECUTABLE":
                continue
            artifacts = target.get("artifacts") or []
            found[target["name"]] = {
                "source": (target.get("paths") or {}).get("source", ""),
                "artifact": artifacts[0]["path"] if artifacts else None,
                "source_root": source_root,
            }
    return found


def _test_program(command: list[str]) -> str | None:
    """The program a ctest entry runs, looking through a `cmake -E env` wrapper."""
    if not command:
        return None
    if Path(command[0]).name in ("cmake", "cmake.exe") and command[1:3] == ["-E", "env"]:
        for token in command[3:]:
            if "=" not in token and not token.startswith("-"):
                return token
        return None
    return command[0]


def _test_argument_paths(command: list[str]) -> list[str]:
    """Absolute paths a ctest entry hands its program as arguments.

    A script test (`cmake -P`, a Python driver) names the binaries it runs as
    arguments, often `-DNAME=$<TARGET_FILE:...>`, rather than as its program.
    Each argument, or the value after `=` in a NAME=VALUE argument, that is an
    absolute path is returned; the caller keeps only those that are a built
    executable's artifact.
    """
    paths = []
    for token in command[1:]:
        value = token.split("=", 1)[1] if "=" in token else token
        if value and (value.startswith("/") or (len(value) > 2 and value[1:3] in (":/", ":\\"))):
            paths.append(value)
    return paths


def labelled_test_inputs(
    build_dir: Path, label: str = LABEL_REGEX
) -> tuple[list[tuple[str, Path]], list[tuple[str, Path]]]:
    """For each labelled ctest entry: the file it runs, and the paths its arguments name.

    Both are kept only when they lie under build_dir.
    """
    out = subprocess.run(["ctest", "--test-dir", str(build_dir), "-L", label, "--show-only=json-v1"],
                         capture_output=True, text=True, encoding="utf-8", check=False)
    if out.returncode != 0:
        raise LabelError(f"ctest could not list '{label}' tests: {out.stderr.strip() or out.stdout.strip()}")
    root = build_dir.resolve()
    programs = []
    arguments = []
    for test in json.loads(out.stdout).get("tests", []):
        command = test.get("command") or []
        program = _test_program(command)
        if program and Path(program).is_absolute() and root in Path(program).resolve().parents:
            programs.append((test["name"], Path(program)))
        for value in _test_argument_paths(command):
            if root in Path(value).resolve().parents:
                arguments.append((test["name"], Path(value)))
    return programs, arguments


def labelled_test_programs(build_dir: Path, label: str = LABEL_REGEX) -> list[tuple[str, Path]]:
    """(test name, executable) for each labelled ctest entry that runs a file under build_dir."""
    return labelled_test_inputs(build_dir, label)[0]


def vellum_test_targets(
    executables: dict[str, dict],
    programs: list[tuple[str, Path]],
    arguments: list[tuple[str, Path]] = (),
) -> list[str]:
    """Every executable the lane must build, by target name.

    That is the executables built from the integration directories, the
    programs labelled tests run, and the executables labelled tests name in
    their arguments (an executable a script test drives).
    """
    names = {name for name, info in executables.items()
             if checkout_relative(info["source"], info.get("source_root", "")).startswith(INTEGRATION_SOURCE_PREFIX)}
    names.update(path.name for _, path in programs if path.name in executables)
    for _, path in arguments:
        info = executables.get(path.name)
        artifact = info and info.get("artifact")
        if artifact and path.as_posix().endswith("/" + Path(artifact).as_posix()):
            names.add(path.name)
    return sorted(names)


def missing_programs(build_dir: Path, targets: list[str], executables: dict[str, dict],
                     programs: list[tuple[str, Path]]) -> list[str]:
    """Selected targets and labelled-test programs that were not built."""
    problems = []
    for name in targets:
        artifact = executables[name]["artifact"]
        if not artifact or not (build_dir / artifact).is_file():
            problems.append(f"target {name}: {artifact or 'no artifact'} was not built")
    for test, program in programs:
        if not program.is_file():
            problems.append(f"test {test}: {program} does not exist")
    return problems


def labelled_targets(args: argparse.Namespace) -> int:
    build_dir = Path(args.build_dir)
    try:
        if args.prepare:
            prepare_codemodel_query(build_dir)
            return 0
        executables = codemodel_executables(build_dir)
        programs, arguments = labelled_test_inputs(build_dir)
        targets = vellum_test_targets(executables, programs, arguments)
        absent = [t for t in MINIMUM_TARGETS if t not in targets]
        if absent:
            raise LabelError(f"the selection is blind: {', '.join(absent)} is missing from {targets}")
        if args.verify:
            problems = missing_programs(build_dir, targets, executables, programs)
            if problems:
                raise LabelError("labelled tests whose program was not built:\n  " + "\n  ".join(problems))
            print(f"vellum-sdk-consumer: all {len(targets)} Vellum test executables and "
                  f"{len(programs)} labelled test programs are built")
        else:
            print("\n".join(targets))
    except LabelError as err:
        print(f"vellum-sdk-consumer: {err}", file=sys.stderr)
        return 2
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    r = sub.add_parser("resolve", help="download and verify Vellum main's SDK archive")
    r.add_argument("--out-dir", required=True)
    r.add_argument("--run-id", help="a specific Vellum GPU proof run instead of the newest on main")
    r.add_argument("--previous-receipt", help="receipt of the last successful run; report unchanged if its Pulp commit "
                        "(GITHUB_SHA) and Vellum head both match")
    r.add_argument("--skip-if-unchanged", metavar="OWNER/REPO:WORKFLOW_FILE",
                   help="report unchanged when a successful run of this workflow checked this "
                        "Pulp commit (GITHUB_SHA) against the same Vellum head")
    r.add_argument("--min-vellum-sha", help="refuse a run whose head does not contain this Vellum commit")
    r.add_argument("--github-output", default=os.environ.get("GITHUB_OUTPUT"))
    n = sub.add_parser("negative-control", help="prove a renamed SDK header fails one consumer compile")
    n.add_argument("--build-dir", required=True)
    n.add_argument("--prefix", required=True, help="the unpacked SDK's sdk/ directory")
    n.add_argument("--target", default="pulp-slice-vellum-ui")
    n.add_argument("--source", default="test/editor_host_slice/vellum_ui/knob_panel.cpp")
    n.add_argument("--header", default="vellum/canvas/canvas.hpp")
    t = sub.add_parser("labelled-targets",
                       help="list (or verify built) every Vellum test executable, from the CMake target graph")
    t.add_argument("--build-dir", required=True)
    mode = t.add_mutually_exclusive_group()
    mode.add_argument("--prepare", action="store_true",
                      help="before configuring, request the CMake codemodel this command reads")
    mode.add_argument("--verify", action="store_true",
                      help="after building, fail if any selected target or labelled test program is absent")
    args = parser.parse_args(argv)
    if args.command == "resolve":
        return resolve(args)
    if args.command == "labelled-targets":
        return labelled_targets(args)
    return negative_control(args)


if __name__ == "__main__":
    sys.exit(main())
