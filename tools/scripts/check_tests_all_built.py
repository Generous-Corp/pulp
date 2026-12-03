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
# add_test( [==[<case>]==] <executable> ...) as catch_discover_tests() writes it.
DISCOVERED = re.compile(r"^add_test\( \[(=*)\[(?P<name>.*?)\]\1\] (?P<exe>\S+)", re.M)
SELF = "tests-all-built"


def discovered_targets(build_dir: Path) -> dict[str, str]:
    """Each discovered case's name mapped to the target (executable name) it runs."""
    owners: dict[str, str] = {}
    for tests_file in build_dir.rglob("*_tests.cmake"):
        try:
            text = tests_file.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for match in DISCOVERED.finditer(text):
            owners[match.group("name")] = Path(match.group("exe")).name
    return owners


def missing_tests(listing: dict, excluded: set[str], owners: dict[str, str]) -> list[str]:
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
        target = owners.get(name)
        if target in excluded:
            continue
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
