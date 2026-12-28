#!/usr/bin/env python3
"""Fail when the pinned Vellum version is written anywhere a reader copies from.

pulp.lock is the one place the Vellum version lives. setup.sh, CMake and the
project templates read it from there, and docs describe the mechanism rather
than a number, so a release bump is a one-file change. This gate reads the tag
pulp.lock pins and looks for it in those surfaces. In docs, the README and the
skills it refuses every Vellum version of the pinned major, not only the pinned
one: a sentence about the next release would otherwise pass until the pull
request that pins that release, and fail there.

    python3 tools/scripts/vellum_version_gate.py [--root <repo>]

The places the strict dependency audit requires to agree with the lock
(tools/deps/manifest.json, DEPENDENCIES.md, NOTICE.md) and historical records
(CHANGELOG, reports, migrations, vendored code, tests) are outside its scope.
Exit 0 clean, 1 with one line per finding, 2 when pulp.lock cannot be read.
A tracked in-scope file the gate cannot read as UTF-8 text is a finding too,
since an unread file is an incomplete scan, not a clean one.
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LOCK_PATH = "pulp.lock"

# Surfaces that must derive the version from pulp.lock.
SCANNED = (
    "setup.sh",
    "README.md",
    "CMakeLists.txt",
    "*/CMakeLists.txt",
    "*.cmake",
    "*.cmake.in",
    "tools/templates/*",
    "docs/*.md",
    ".agents/skills/*",
)
# Of those, the prose: here any Vellum version is a finding, pinned or not.
PROSE = ("README.md", "docs/*.md", ".agents/skills/*")
# History and records of past states, which may name a version.
EXCLUDED = (
    "docs/reports/*",
    "docs/migrations/*",
    "docs/receipts/*",
    "docs/evidence/*",
    "docs/reviews/*",
    "docs/validation/*",
    "external/*",
    "planning/*",
    "test/*",
)


def pinned(root: Path) -> str:
    tag = json.loads((root / LOCK_PATH).read_text(encoding="utf-8"))["vellum"]["tag"]
    if not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+", tag):
        raise ValueError(f"pulp.lock vellum.tag {tag!r} is not a release tag")
    return tag


def patterns(tag: str, *, any_release: bool = False) -> list[re.Pattern[str]]:
    """A line names the pin only when it also names Vellum.

    With any_release, every version of the pinned major counts.

    Other dependencies share version numbers (Yoga v3.2.1, SheenBidi v3.0.0),
    so the tag or bare version alone is not a finding. A Vellum release URL
    contains "vellum", so it still counts.
    """
    version = re.escape(tag.removeprefix("v"))
    if any_release:
        version = tag.removeprefix("v").split(".")[0] + r"\.[0-9]+\.[0-9]+"
    token = rf"(?<![0-9A-Za-z.])v?{version}(?![0-9])"
    near = r"[^\n]*"
    return [
        re.compile(rf"(?i)vellum{near}{token}"),
        re.compile(rf"(?i){token}{near}vellum"),
    ]


def tracked(root: Path) -> list[str]:
    # NUL-delimited: without -z, git quotes a path with a space-like, quote or
    # non-ASCII character, and the quoted spelling matches no scope pattern.
    # Bytes, not text=True: universal-newline translation would turn a CR
    # inside a path into LF before the split.
    result = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], capture_output=True,
                            check=True)
    return [path.decode("utf-8", "surrogateescape") for path in result.stdout.split(b"\0") if path]


def in_scope(path: str) -> bool:
    if any(fnmatch.fnmatch(path, pattern) for pattern in EXCLUDED):
        return False
    return any(fnmatch.fnmatch(path, pattern) for pattern in SCANNED)


def is_prose(path: str) -> bool:
    return any(fnmatch.fnmatch(path, pattern) for pattern in PROSE)


def reads_path(path: str) -> bool:
    return path == LOCK_PATH or in_scope(path)


def scan(root: Path, files: list[str] | None = None) -> list[str]:
    tag = pinned(root)
    pinned_only, any_release = patterns(tag), patterns(tag, any_release=True)
    findings: list[str] = []
    for path in files if files is not None else tracked(root):
        if not in_scope(path):
            continue
        try:
            text = (root / path).read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as error:
            findings.append(f"{path}: cannot read as UTF-8 text ({error}); the scan cannot check it")
            continue
        for number, line in enumerate(text.splitlines(), 1):
            if any(check.search(line) for check in pinned_only):
                findings.append(f"{path}:{number}: names Vellum {tag}; read it from pulp.lock instead")
            elif is_prose(path) and any(check.search(line) for check in any_release):
                findings.append(f"{path}:{number}: names a Vellum version; say \"the release pulp.lock pins\" "
                                "or describe the behavior instead")
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    try:
        findings = scan(args.root)
    except (OSError, KeyError, ValueError, json.JSONDecodeError) as error:
        print(f"vellum-version-gate: cannot read pulp.lock: {error}", file=sys.stderr)
        return 2
    except subprocess.CalledProcessError as error:
        print(f"vellum-version-gate: git ls-files failed: {error}", file=sys.stderr)
        return 2
    for finding in findings:
        print(finding)
    if findings:
        print(f"vellum-version-gate: {len(findings)} finding(s): the pinned Vellum version is "
              "named outside pulp.lock, prose names another Vellum version, or an in-scope file "
              "could not be read")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
