#!/usr/bin/env python3
"""Fail when a registered test has no executable to run.

In a built tree every test ctest lists must have a command. A test whose
executable failed to compile or link has none: ctest lists a
catch_discover_tests() target that never built as ``<target>_NOT_BUILT[-<hash>]``,
and the cases discovered from an earlier build of a target that now fails to
link keep their names with the executable gone. Either way ctest reports
"Not Run" and nothing fails. Targets left out of ``all`` (EXCLUDE_FROM_ALL,
one name per line in --excluded) are expected to be missing and are ignored,
whichever way their tests are listed: a discovered case is traced to its
executable through the ``*_tests.cmake`` file catch_discover_tests() wrote it
to, since ctest itself gives a command-less test no other link to a target.

    check_tests_all_built.py --build-dir <dir> --excluded <file> [--listing <json>]

--listing reads a saved ``ctest --show-only=json-v1`` document instead of
running ctest. The control is the listing itself: it must contain this
check's own test, tests-all-built, with a command, or it is not this tree's.
Exit 0 clean, 1 with one line per missing test, 2 when the listing cannot be read.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

NOT_BUILT = re.compile(r"^(?P<target>.+)_NOT_BUILT(-[0-9a-f]+)?$")
SELF = "tests-all-built"


def cmake_arguments(text: str) -> list[str]:
    """The arguments of one CMake command's argument text, unquoted.

    Handles the three forms CMake has: bracket arguments ``[=*[...]=*]``
    (taken literally), quoted arguments ``"..."`` (with backslash escapes) and
    unquoted ones (backslash escapes, ended by whitespace). The add_test lines
    catch_discover_tests() writes use bracket arguments for anything outside
    ``[-./:a-zA-Z0-9_]`` and bare words otherwise (PulpCatchAddTests.cmake).
    """
    escapes = {"n": "\n", "t": "\t", "r": "\r", ";": ";"}
    args: list[str] = []
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        if ch.isspace():
            i += 1
            continue
        if ch == "[":
            j = i + 1
            while j < n and text[j] == "=":
                j += 1
            if j < n and text[j] == "[":
                close = "]" + "=" * (j - i - 1) + "]"
                end = text.find(close, j + 1)
                if end < 0:
                    raise ValueError("unterminated bracket argument")
                args.append(text[j + 1:end])
                i = end + len(close)
                continue
        out = []
        if ch == '"':
            i += 1
            while i < n and text[i] != '"':
                if text[i] == "\\" and i + 1 < n:
                    out.append(escapes.get(text[i + 1], text[i + 1]))
                    i += 2
                else:
                    out.append(text[i])
                    i += 1
            if i >= n:
                raise ValueError("unterminated quoted argument")
            i += 1
        else:
            while i < n and not text[i].isspace():
                if text[i] == "\\" and i + 1 < n:
                    out.append(escapes.get(text[i + 1], text[i + 1]))
                    i += 2
                else:
                    out.append(text[i])
                    i += 1
        args.append("".join(out))
    return args


def add_test_calls(text: str):
    """Yield the argument list of each add_test(...) call in a CMake file.

    An add_test call's text runs to the first ')' that is outside a bracket or
    quoted argument; arguments are parsed with cmake_arguments()."""
    start = 0
    while True:
        at = text.find("add_test(", start)
        if at < 0:
            return
        i = at + len("add_test(")
        body_start = i
        n = len(text)
        while i < n and text[i] != ")":
            if text[i] == "[":
                j = i + 1
                while j < n and text[j] == "=":
                    j += 1
                if j < n and text[j] == "[":
                    close = "]" + "=" * (j - i - 1) + "]"
                    end = text.find(close, j + 1)
                    i = n if end < 0 else end + len(close)
                    continue
            if text[i] == '"':
                i += 1
                while i < n and text[i] != '"':
                    i += 2 if text[i] == "\\" else 1
            i += 1
        try:
            yield cmake_arguments(text[body_start:i])
        except ValueError:
            pass
        start = i + 1


def discovered_targets(build_dir: Path) -> dict[str, list[str]]:
    """Each discovered case's name mapped to the executable names its add_test
    runs: the first argument after the name, and the second as well when the
    first is a test executor (an emulator or launcher) and the second a path."""
    owners: dict[str, list[str]] = {}
    for tests_file in build_dir.rglob("*_tests.cmake"):
        try:
            text = tests_file.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for args in add_test_calls(text):
            if len(args) < 2:
                continue
            candidates = [Path(args[1]).name]
            if len(args) > 2 and Path(args[2]).is_absolute():
                candidates.append(Path(args[2]).name)
            owners[args[0]] = candidates
    return owners


def missing_tests(listing: dict, excluded: set[str], owners: dict[str, list[str]]) -> list[str]:
    """Each test with no command, named with its target where it can be traced."""
    found = []
    for test in listing.get("tests", []):
        if test.get("command"):
            continue
        name = test.get("name", "")
        match = NOT_BUILT.match(name)
        if match:
            if match.group("target") in excluded:
                continue
            found.append(f"{match.group('target')} (never built)")
            continue
        candidates = owners.get(name, [])
        if any(candidate in excluded for candidate in candidates):
            continue
        target = candidates[-1] if candidates else None
        where = f"{target}'s executable is gone" if target else "its executable is gone"
        found.append(f"{name} ({where})")
    return sorted(set(found))


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True)
    parser.add_argument("--excluded", required=True)
    parser.add_argument("--listing")
    args = parser.parse_args(argv[1:])
    try:
        if args.listing:
            text = Path(args.listing).read_text(encoding="utf-8")
        else:
            text = subprocess.run(
                ["ctest", "--test-dir", args.build_dir, "--show-only=json-v1"],
                capture_output=True, text=True, encoding="utf-8", check=True).stdout
        listing = json.loads(text)
        excluded = {line.strip() for line in
                    Path(args.excluded).read_text(encoding="utf-8").splitlines() if line.strip()}
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"tests-all-built: cannot read the test listing: {error}", file=sys.stderr)
        return 2
    if not any(t.get("name") == SELF and t.get("command") for t in listing.get("tests", [])):
        print(f"tests-all-built: control: the listing has no runnable {SELF}, so it is not "
              "this tree's", file=sys.stderr)
        return 2
    missing = missing_tests(listing, excluded, discovered_targets(Path(args.build_dir)))
    if missing:
        print(f"tests-all-built: {len(missing)} registered tests have no executable, so ctest "
              "runs none of them. If this was a focused build, run `pulp build --all` first; "
              "otherwise the target failed to compile or link:", file=sys.stderr)
        for line in missing:
            print(f"  {line}", file=sys.stderr)
        return 1
    print(f"tests-all-built: ok ({len(listing.get('tests', []))} tests runnable, "
          f"{len(excluded)} targets left out of all ignored)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
