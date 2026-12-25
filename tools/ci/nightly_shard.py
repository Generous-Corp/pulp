#!/usr/bin/env python3
"""Split the nightly's ctest suite across runners, and prove the split is whole.

Each shard builds the tree on its own runner. ctest numbers tests in the order
the test programs list their cases, and Catch2 lists them in random order, so
the same number names different tests on two runners. A split by number
(`ctest -I k,,N`) therefore ran some tests twice and others not at all, and no
shard could see it.

A shard picks its tests by a hash of their names instead, so runners need not
agree on an order. Each one also records every test its build has and the ones
it picked. The report job compares the records: no test may be picked twice, and
every test of every build must be picked by some shard.

Usage:

    ctest --test-dir build -N | nightly_shard.py select --shard 1 --of 2 \\
        --index index.txt --inventory inventory.json      # then: ctest -I index.txt
    nightly_shard.py ran --inventory inventory.json --junit ctest-junit.xml
    nightly_shard.py covered --of 2 INVENTORY...
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import json
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from nightly_ctest_report import read_junit  # noqa: E402

LISTED_RE = re.compile(r"^\s*Test\s+#(\d+): (.*?)(?: \(Disabled\))?$", re.MULTILINE)
LISTED_TOTAL_RE = re.compile(r"^Total Tests: (\d+)\s*$", re.MULTILINE)

# Any salt splits the suite; this one also puts the few tests that build whole
# trees for half an hour (the cmake-ios-* and cmake-create-* ones) on both of
# two shards. Change it, or add a shard, if one shard runs much longer.
SALT = "b:"


class SplitError(Exception):
    """The split cannot be trusted; the message names what is wrong."""


def shard_of(name: str, shards: int) -> int:
    """The 1-based shard that runs the test called `name`."""
    digest = hashlib.sha256((SALT + name).encode("utf-8")).digest()
    return int.from_bytes(digest[:8], "big") % shards + 1


def parse_listing(text: str) -> dict[int, str]:
    """`ctest -N` output as number -> name."""
    tests = {int(number): name for number, name in LISTED_RE.findall(text)}
    total = LISTED_TOTAL_RE.search(text)
    if not total or not tests or len(tests) != int(total.group(1)):
        raise SplitError(f"read {len(tests)} tests from the listing, "
                         f"ctest reports {total.group(1) if total else 'no total'}")
    return tests


def select(text: str, shard: int, shards: int) -> tuple[str, dict]:
    """The ctest index file and the inventory for one shard."""
    if not 1 <= shard <= shards:
        raise SplitError(f"shard {shard} is not one of 1..{shards}")
    tests = parse_listing(text)
    picked = {number: name for number, name in tests.items() if shard_of(name, shards) == shard}
    if not picked:
        raise SplitError(f"shard {shard} of {shards} picked none of {len(tests)} tests")
    # A zero start, end and stride select nothing but the numbers after them.
    # ctest drops the file's last character, so the newline has to be there.
    index = ",".join(["0", "0", "0", *map(str, sorted(picked))]) + "\n"
    return index, {"shard": shard, "shards": shards, "tests": sorted(tests.values()),
                   "picked": {str(number): name for number, name in sorted(picked.items())}}


def not_run(inventory: dict, results: list[str]) -> list[str]:
    """Picked tests with no testcase in the shard's JUnit results."""
    missing = collections.Counter(inventory["picked"].values()) - collections.Counter(results)
    return sorted(missing.elements())


def coverage_problems(inventories: list[dict], shards: int) -> list[str]:
    """Why the shards together are not the whole suite, once; empty if they are."""
    problems = []
    found = sorted(inventory["shard"] for inventory in inventories)
    if found != list(range(1, shards + 1)):
        problems.append(f"expected the lists of shards 1 to {shards}, found {found}")
    everything = {name for inventory in inventories for name in inventory["tests"]}
    owner: dict[str, int] = {}
    twice = []
    for inventory in inventories:
        for name in sorted(set(inventory["picked"].values())):
            if name in owner:
                twice.append(name)
            owner[name] = inventory["shard"]
    never = sorted(everything - set(owner))
    for names, what in ((never, "picked by no shard"), (twice, "picked by more than one shard")):
        if names:
            more = f" and {len(names) - 5} more" if len(names) > 5 else ""
            problems.append(f"{len(names)} test(s) {what}: {', '.join(names[:5])}{more}")
    if not everything:
        problems.append("the lists name no test")
    return problems


def load(path: pathlib.Path) -> dict:
    inventory = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(inventory.get("tests"), list) or not isinstance(inventory.get("picked"), dict) \
            or not isinstance(inventory.get("shard"), int):
        raise SplitError(f"{path} is not a shard inventory")
    return inventory


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    pick = sub.add_parser("select", help="read `ctest -N` on stdin, write this shard's selection")
    pick.add_argument("--shard", type=int, required=True)
    pick.add_argument("--of", type=int, required=True)
    pick.add_argument("--index", type=pathlib.Path, required=True)
    pick.add_argument("--inventory", type=pathlib.Path, required=True)
    ran = sub.add_parser("ran", help="fail unless every picked test is in the JUnit results")
    ran.add_argument("--inventory", type=pathlib.Path, required=True)
    ran.add_argument("--junit", type=pathlib.Path, required=True)
    covered = sub.add_parser("covered", help="fail unless the shards cover every test exactly once")
    covered.add_argument("--of", type=int, required=True)
    covered.add_argument("inventories", type=pathlib.Path, nargs="*")
    args = parser.parse_args(argv)
    try:
        if args.cmd == "select":
            index, inventory = select(sys.stdin.read(), args.shard, args.of)
            args.index.write_text(index, encoding="utf-8")
            args.inventory.write_text(json.dumps(inventory, ensure_ascii=False), encoding="utf-8")
            print(f"shard {args.shard} of {args.of}: {len(inventory['picked'])} "
                  f"of {len(inventory['tests'])} tests")
            return 0
        if args.cmd == "ran":
            results = read_junit(str(args.junit))
            if results is None:
                raise SplitError(f"{args.junit} is not a whole JUnit file")
            missing = not_run(load(args.inventory), [case.name for case in results])
            if missing:
                raise SplitError(f"{len(missing)} picked test(s) have no result: {', '.join(missing[:5])}")
            print("every picked test has a result")
            return 0
        inventories = [load(path) for path in args.inventories]
        problems = coverage_problems(inventories, args.of)
        if problems:
            raise SplitError("; ".join(problems))
    except (OSError, ValueError, SplitError) as error:
        print(" ".join(str(error).split()))
        return 1
    counts = " + ".join(str(len(set(inventory["picked"].values()))) for inventory in inventories)
    names = {name for inventory in inventories for name in inventory["tests"]}
    print(f"the shards cover all {len(names)} test names once ({counts})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
