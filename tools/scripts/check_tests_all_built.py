#!/usr/bin/env python3
"""Fail when a catch_discover_tests() executable that `all` builds is missing.

Scope: catch-discovered test executables only. A test target that fails to
compile or link keeps its CTest registration, and ctest reports its tests as
"Not Run" without failing. This check asks the build system instead of
reading ctest output: tools/cmake/PulpTestsAllBuilt.cmake has the build write,
per configuration, every target that catch_discover_tests() registered, with
whether `all` builds it ($<TARGET_PROPERTY:t,EXCLUDE_FROM_ALL>) and its file
($<TARGET_FILE:t>). Every required file must exist.

    check_tests_all_built.py --build-dir <dir> --list <file> [--expect <target>]

The control is the list itself. It must name this build directory, record at
least one catch-discovered target, and, with --expect, record that target, or
there is no verdict: a list that names nothing would pass anything. The check
proves each file exists, not that it is current; a source that stops
compiling after an earlier good build leaves the old file, and the build that
failed is what reports it.

Exit 0 clean, 1 with one line per missing executable or unresolved
registration, 2 when the list is missing, malformed or fails the control.
"""
from __future__ import annotations

import argparse
import os
import sys
from dataclasses import dataclass, field
from pathlib import Path

FIELDS = {"build-dir": 1, "required": 2, "excluded": 1, "unresolved": 1, "other": 1}


class ListError(Exception):
    """The list cannot give a verdict."""


@dataclass
class Listing:
    build_dir: str = ""
    required: dict[str, str] = field(default_factory=dict)
    excluded: set[str] = field(default_factory=set)
    unresolved: list[str] = field(default_factory=list)
    other: list[str] = field(default_factory=list)


def parse(text: str) -> Listing:
    out = Listing()
    seen_build_dir = False
    for number, line in enumerate(text.splitlines(), 1):
        if not line:
            continue
        kind, *values = line.split("\t")
        if kind not in FIELDS or len(values) != FIELDS[kind] or not all(values):
            raise ListError(f"line {number} is not a tests-all-built record: {line!r}")
        if kind == "build-dir":
            if seen_build_dir:
                raise ListError(f"line {number}: a second build-dir record")
            seen_build_dir = True
            out.build_dir = values[0]
        elif kind == "required":
            target, path = values
            if not os.path.isabs(path):
                raise ListError(f"line {number}: {target} has a relative file {path!r}")
            out.required[target] = path
        elif kind == "excluded":
            out.excluded.add(values[0])
        elif kind == "unresolved":
            out.unresolved.append(values[0])
        else:
            out.other.append(values[0])
    if not seen_build_dir:
        raise ListError("no build-dir record")
    both = out.excluded & out.required.keys()
    if both:
        raise ListError(f"listed as both required and excluded: {', '.join(sorted(both))}")
    return out


def same_dir(a: str, b: str) -> bool:
    return os.path.realpath(a) == os.path.realpath(b)


def check(listing: Listing, build_dir: str, expect: str | None) -> tuple[int, list[str]]:
    if not same_dir(listing.build_dir, build_dir):
        raise ListError(f"the list is for {listing.build_dir}, not {build_dir}")
    if not listing.required and not listing.excluded:
        raise ListError("the list records no catch-discovered target; nothing was checked")
    if expect and expect not in listing.required and expect not in listing.excluded:
        raise ListError(f"the list does not record {expect}, so it is not this tree's tests")
    lines = []
    for target, path in sorted(listing.required.items()):
        if not Path(path).is_file():
            lines.append(f"MISSING {target}: {path}")
    for include in listing.unresolved:
        lines.append(f"UNRESOLVED {include}: a Catch test include file that names no executable target")
    return (1 if lines else 0), lines


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--build-dir", required=True)
    parser.add_argument("--list", required=True, dest="list_file")
    parser.add_argument("--expect", help="a catch-discovered target the list must record")
    args = parser.parse_args(argv)
    try:
        text = Path(args.list_file).read_text(encoding="utf-8")
    except OSError as error:
        print(f"tests-all-built: cannot read {args.list_file}: {error}", file=sys.stderr)
        return 2
    try:
        listing = parse(text)
        rc, lines = check(listing, args.build_dir, args.expect)
    except ListError as error:
        print(f"tests-all-built: no verdict: {error}", file=sys.stderr)
        return 2
    for line in lines:
        print(line)
    summary = (f"{len(listing.required)} required, {len(listing.excluded)} excluded from all, "
               f"{len(listing.other)} other test include file(s) out of scope")
    if rc:
        print(f"tests-all-built: FAIL ({summary}). A test executable `all` builds is missing: "
              "it failed to compile or link, or this tree was built focused. "
              "Run `pulp build --all`, then this check again.")
    else:
        print(f"tests-all-built: ok ({summary})")
    return rc


if __name__ == "__main__":
    sys.exit(main())
