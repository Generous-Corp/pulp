#!/usr/bin/env python3
"""Carry the nightly's compiler cache from one scheduled run to the next.

The nightly builds the whole tree on a new hosted runner, so without this every
file is compiled every night. The cache travels as a workflow artifact, not in
the repository's shared Actions cache, which it would crowd out.

    nightly_ccache.py restore --repo OWNER/NAME --dir CCACHE_DIR
    nightly_ccache.py pack --dir CCACHE_DIR --output ccache.tar

`restore` takes the artifact only from a scheduled run of this workflow on main
in this repository. A cache is an aid: when there is none, or it cannot be
used, the build starts cold and `restore` still succeeds.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys
import tarfile
import tempfile
import time

WORKFLOW = ".github/workflows/nightly-full-build.yml"
ARTIFACT = "nightly-ccache"
MAX_BYTES = 4 * 1024**3
RESTORE_SECONDS = 240


class CacheError(Exception):
    """The cache cannot be used; the message says why."""


def gh(*args: str, deadline: float) -> str:
    try:
        done = subprocess.run(["gh", *args], capture_output=True, text=True, encoding="utf-8",
                              timeout=max(1.0, deadline - time.monotonic()))
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise CacheError(f"gh {args[0]}: {exc}") from exc
    if done.returncode:
        raise CacheError(f"gh {args[0]} failed: {done.stderr.strip()}")
    return done.stdout


def trusted(run: dict, repo: str) -> bool:
    """A finished scheduled run of the nightly on this repository's main."""
    return (run.get("event") == "schedule" and run.get("status") == "completed"
            and run.get("head_branch") == "main" and run.get("path") == WORKFLOW
            and (run.get("head_repository") or {}).get("full_name") == repo)


def find(repo: str, deadline: float) -> tuple[int, dict]:
    """The newest trusted run that has a cache, and its artifact."""
    listing = json.loads(gh("api", f"repos/{repo}/actions/workflows/{pathlib.PurePosixPath(WORKFLOW).name}/runs"
                                   "?branch=main&event=schedule&status=completed&per_page=5", deadline=deadline))
    for run in listing.get("workflow_runs", []):
        if not trusted(run, repo):
            continue
        found = json.loads(gh("api", f"repos/{repo}/actions/runs/{run['id']}/artifacts?name={ARTIFACT}",
                              deadline=deadline))
        for artifact in found.get("artifacts", []):
            if artifact.get("name") == ARTIFACT and not artifact.get("expired"):
                return run["id"], artifact
    raise CacheError("no recent scheduled nightly on main has a compiler cache")


def restore(repo: str, directory: pathlib.Path) -> str:
    deadline = time.monotonic() + RESTORE_SECONDS
    run, artifact = find(repo, deadline)
    # The ZIP adds a little to the archive.
    if artifact.get("size_in_bytes", MAX_BYTES * 2) > MAX_BYTES * 1.01:
        raise CacheError(f"the cache of run {run} is larger than {MAX_BYTES} bytes")
    directory.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory.parent) as temporary:
        root = pathlib.Path(temporary)
        gh("run", "download", str(run), "--repo", repo, "--name", ARTIFACT, "--dir", str(root / "zip"),
           deadline=deadline)
        try:
            with tarfile.open(root / "zip" / "ccache.tar") as archive:
                archive.extractall(root / "cache", filter="data")
        except (OSError, tarfile.TarError) as exc:
            raise CacheError(f"the cache of run {run} cannot be unpacked: {exc}") from exc
        if directory.exists():
            raise CacheError(f"{directory} exists already")
        (root / "cache").rename(directory)
    return f"compiler cache of run {run}, {artifact['size_in_bytes'] / 1e6:.0f} MB"


def pack(directory: pathlib.Path, output: pathlib.Path) -> str:
    """ccache compresses its files itself, so the archive does not."""
    if not directory.is_dir():
        raise CacheError(f"{directory} does not exist")
    try:
        with tarfile.open(output, "w") as archive:
            archive.add(directory, arcname=".")
    except (OSError, tarfile.TarError):
        # The next step would upload the half that was written.
        output.unlink(missing_ok=True)
        raise
    size = output.stat().st_size
    if size > MAX_BYTES:
        output.unlink()
        raise CacheError(f"the cache is {size} bytes, more than {MAX_BYTES}")
    return f"packed {size / 1e6:.0f} MB"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("restore", "pack"):
        command = commands.add_parser(name)
        command.add_argument("--dir", type=pathlib.Path, required=True)
        command.add_argument("--repo" if name == "restore" else "--output", required=True)
    args = parser.parse_args(argv)
    try:
        if args.command == "restore":
            print(restore(args.repo, args.dir))
        else:
            print(pack(args.dir, pathlib.Path(args.output)))
    except (CacheError, ValueError, OSError, tarfile.TarError) as exc:
        # A night without the cache is slow, not broken.
        print(f"::warning title=Nightly compiler cache::{exc}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
