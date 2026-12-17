#!/usr/bin/env python3
"""The longest tests start first, and tests that need the VM alone run first.

ctest's parallel phase ends when its last long test finishes, and a test that
needs every slot can only start when all of them are free. Left to registration
order, both shapes became a serial tail at the end of the required gate's test
step: the RUN_SERIAL browser suites and a full-width reservation ran alone for
minutes after every other test had finished, while the suite's longest test
started minutes in because nothing told ctest it was long.

The rows and classes live in ctest_scheduling_policy.py, which the source-level
contract in test_ci_throughput_workflows.py imports too. The contract, read
from an already-configured build:

  * Every test that launches a real Chrome holds the `browser` RESOURCE_LOCK,
    so two captures never share a VM's cores. Only the serial-first tests may
    also be RUN_SERIAL.
  * Each serial-first test is RUN_SERIAL and carries a COST above every other
    registered test, so ctest starts it while every slot is free instead of
    after the parallel phase drains.
  * Each test measured as long carries a COST, so ctest starts it early, and
    reserves few enough slots to start while other tests are running.

Absence is handled the way the measured-budget guard handles it. A row that
shares this guard's enclosing condition is registered whenever the guard runs,
so its absence is a stale row. A row registered under another condition names a
companion from that condition: companion absent means the condition is off in
this build and the row is skipped; companion present means the row is stale.
A platform-gated row with no reliable companion is marked optional, and the
guard refuses to report success unless enough rows were actually checked.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys

from ctest_scheduling_policy import (
    BROWSER_LOCK,
    BROWSER_TESTS,
    LONG_TESTS,
    MAX_LONG_TEST_PROCESSORS,
    SERIAL_FIRST_TESTS,
    consistency_errors,
    row,
)

MINIMUM_EXPECTED_TESTS = 100
SELF_NAME = "ctest-scheduling-contract"

# The three load-sensitive Python selftests share one lock so they never run
# beside each other: running together stretched the longest past its budget.
HEAVY_PYTHON_LOCK = "pulp_python_heavy_selftests"
HEAVY_PYTHON_TESTS = (
    row("deps-audit-vellum-drift-selftest", companion=SELF_NAME),
    # Registered in quality_tests.cmake's UNIX-only block. CMake passes
    # --not-registered=reuse-record-selftest when that block is off (native
    # Windows), from the same variable that gates the block.
    row("reuse-record-selftest", companion=SELF_NAME),
    # Registered unconditionally beside format-reloadable-shell-ui-free-closure
    # in format_legacy_view_tests.cmake, so it is required whenever that sibling is.
    row("format-core-public-headers-ui-free-closure",
        companion="format-reloadable-shell-ui-free-closure"),
)

# A row set that checks almost nothing reads as clean; demand real coverage.
MINIMUM_CHECKED_ROWS = 3


def properties(test):
    return {prop["name"]: prop["value"] for prop in test.get("properties", [])}


def lock_names(props):
    """Return (names, malformed): RESOURCE_LOCK must be a list of exact names."""
    value = props.get("RESOURCE_LOCK")
    if value is None:
        return [], False
    if isinstance(value, list) and all(isinstance(item, str) for item in value):
        return value, False
    return [], True


def holds_lock(name, props, lock, failures, detail):
    names, malformed = lock_names(props)
    if malformed:
        failures.append(
            f"{name}: RESOURCE_LOCK is {props.get('RESOURCE_LOCK')!r}, not a list of "
            f"lock names, so {lock!r} cannot be checked"
        )
        return
    if lock not in names:
        failures.append(detail)


def resolve(registered, entry, failures, skipped, not_registered=()):
    """Return the registered test for a row, or None after recording why."""
    test = registered.get(entry["name"])
    if test is not None:
        return test
    if entry["name"] in not_registered:
        skipped.append(f"{entry['name']}: CMake did not register it in this configuration")
        return None
    companion = entry["companion"]
    if entry["optional"] or (companion is not None and companion not in registered):
        skipped.append(f"{entry['name']}: not registered in this build")
        return None
    where = (
        "shares this guard's enclosing condition"
        if companion is None
        else f"companion {companion!r} IS registered"
    )
    failures.append(
        f"{entry['name']}: listed but not registered ({where}); the row names a "
        f"registration that no longer exists"
    )
    return None


def audit(tests, browser_rows, long_rows, serial_first_rows=(), heavy_rows=(),
          not_registered=()):
    """Return (failures, skipped, checked) for the rows against registrations."""
    registered = {test["name"]: test for test in tests}
    serial_first = {entry["name"] for entry in serial_first_rows}
    failures, skipped = [], []
    checked = 0
    for entry in browser_rows:
        test = resolve(registered, entry, failures, skipped)
        if test is None:
            continue
        checked += 1
        props = properties(test)
        if props.get("RUN_SERIAL") and entry["name"] not in serial_first:
            failures.append(
                f"{entry['name']}: RUN_SERIAL holds the whole machine; the "
                f"`{BROWSER_LOCK}` lock is the isolation it needs unless the "
                f"policy lists it as serial-first"
            )
        holds_lock(
            entry["name"], props, BROWSER_LOCK, failures,
            f"{entry['name']}: launches Chrome without RESOURCE_LOCK "
            f"{BROWSER_LOCK!r}, so it can overlap another capture")
    others = [
        properties(test).get("COST") or 0
        for test in tests if test["name"] not in serial_first
    ]
    ceiling = max(others, default=0)
    for entry in serial_first_rows:
        test = resolve(registered, entry, failures, skipped)
        if test is None:
            continue
        checked += 1
        props = properties(test)
        if not props.get("RUN_SERIAL"):
            failures.append(
                f"{entry['name']}: serial-first but not RUN_SERIAL, so it shares "
                f"the VM with other tests"
            )
        cost = props.get("COST") or 0
        if cost <= ceiling:
            failures.append(
                f"{entry['name']}: COST={cost:g} is not above every other test's "
                f"(highest {ceiling:g}), so it can wait for all slots until the "
                f"parallel phase drains and run alone at the end"
            )
    for entry in long_rows:
        test = resolve(registered, entry, failures, skipped)
        if test is None:
            continue
        checked += 1
        props = properties(test)
        if not props.get("COST"):
            failures.append(
                f"{entry['name']}: a long test without COST starts wherever its "
                f"registration order puts it and can finish last"
            )
        processors = props.get("PROCESSORS") or 1
        if props.get("RUN_SERIAL") or processors > MAX_LONG_TEST_PROCESSORS:
            failures.append(
                f"{entry['name']}: reserves the whole machine (PROCESSORS="
                f"{processors}, RUN_SERIAL={bool(props.get('RUN_SERIAL'))}), so "
                f"it runs alone after the suite drains whatever its COST"
            )
    for entry in heavy_rows:
        test = resolve(registered, entry, failures, skipped, not_registered)
        if test is None:
            continue
        checked += 1
        holds_lock(
            entry["name"], properties(test), HEAVY_PYTHON_LOCK, failures,
            f"{entry['name']}: heavy Python selftest without RESOURCE_LOCK "
            f"{HEAVY_PYTHON_LOCK!r}, so it can run beside the other two")
    return failures, skipped, checked


def self_check():
    """Prove each rule can fail before trusting a pass."""
    policy = consistency_errors()
    if policy:
        raise SystemExit("scheduling policy contradicts itself:\n  " + "\n  ".join(policy))
    if len(consistency_errors(weighted={"x"}, browser=set(), long={"x"},
                              serial_first=set())) != 1:
        raise SystemExit("detector self-check failed: a weighted long test was not rejected")
    browser_rows = [
        row("serial-browser"),
        row("unlocked-browser"),
        row("first-browser"),
        row("gone", companion="present-friend"),
        row("gone-elsewhere", companion="absent-friend"),
    ]
    serial_rows = [row("first-browser"), row("first-cheap"), row("first-shared")]
    long_rows = [row("no-cost"), row("full-width"), row("good-long"), row("gated", optional=True)]
    planted = [
        {"name": "serial-browser", "properties": [
            {"name": "RUN_SERIAL", "value": True},
            {"name": "RESOURCE_LOCK", "value": [BROWSER_LOCK]}]},
        {"name": "unlocked-browser", "properties": [
            {"name": "RESOURCE_LOCK", "value": ["pulp_gpu"]}]},
        # Serial-first and correct: RUN_SERIAL, locked, the highest COST.
        {"name": "first-browser", "properties": [
            {"name": "RUN_SERIAL", "value": True},
            {"name": "RESOURCE_LOCK", "value": [BROWSER_LOCK]},
            {"name": "COST", "value": 1000.0}]},
        # Serial-first with a COST a long test outranks.
        {"name": "first-cheap", "properties": [
            {"name": "RUN_SERIAL", "value": True},
            {"name": "COST", "value": 40.0}]},
        # Serial-first without RUN_SERIAL.
        {"name": "first-shared", "properties": [{"name": "COST", "value": 900.0}]},
        {"name": "present-friend", "properties": []},
        {"name": "no-cost", "properties": [{"name": "PROCESSORS", "value": 2}]},
        {"name": "full-width", "properties": [
            {"name": "COST", "value": 50.0}, {"name": "PROCESSORS", "value": 8}]},
        {"name": "good-long", "properties": [
            {"name": "COST", "value": 50.0}, {"name": "PROCESSORS", "value": 2}]},
    ]
    failures, skipped, checked = audit(planted, browser_rows, long_rows, serial_rows)
    flagged = sorted(line.split(":")[0] for line in failures)
    expected = sorted([
        "serial-browser", "unlocked-browser", "gone", "first-cheap", "first-shared",
        "no-cost", "full-width",
    ])
    if flagged != expected:
        raise SystemExit(f"detector self-check failed: expected {expected}, got {flagged}")
    if sorted(line.split(":")[0] for line in skipped) != ["gated", "gone-elsewhere"]:
        raise SystemExit(f"detector self-check failed: unexpected skips {skipped}")
    if checked != 9:
        raise SystemExit(f"detector self-check failed: checked {checked} rows, expected 9")
    heavy_self_check()


SIBLING = "format-reloadable-shell-ui-free-closure"


def heavy_self_check():
    """Prove the heavy-selftest rows pass when right and fail on every drift."""
    names = [entry["name"] for entry in HEAVY_PYTHON_TESTS]

    def registrations(locks=None, drop=(), sibling=True):
        locks = locks or {}
        made = [{"name": SELF_NAME, "properties": []}]
        if sibling:
            made.append({"name": SIBLING, "properties": []})
        for name in names:
            if name in drop:
                continue
            props = []
            value = locks.get(name, [HEAVY_PYTHON_LOCK])
            if value is not None:
                props = [{"name": "RESOURCE_LOCK", "value": value}]
            made.append({"name": name, "properties": props})
        return made

    def flagged(tests, not_registered=()):
        failures, _, _ = audit(tests, (), (), (), HEAVY_PYTHON_TESTS, not_registered)
        return sorted(line.split(":")[0] for line in failures)

    def expect(label, got, want):
        if got != sorted(want):
            raise SystemExit(f"detector self-check failed: {label}: expected "
                             f"{sorted(want)}, got {got}")

    expect("correct locks", flagged(registrations()), [])
    for victim in names:
        for label, value in (
            ("missing lock", None),
            ("misspelled lock", [HEAVY_PYTHON_LOCK + "_x"]),
            ("wrong name", ["pulp_python_heavy_selftest"]),
            ("lock as a string", HEAVY_PYTHON_LOCK),
            ("lock as a substring of a string", "x_" + HEAVY_PYTHON_LOCK + "_x"),
            ("lock list holding a non-string", [HEAVY_PYTHON_LOCK, 3]),
        ):
            expect(f"{label} on {victim}",
                   flagged(registrations({victim: value})), [victim])
    # A Windows-like configuration: CMake did not register reuse-record-selftest
    # and says so, so its absence is expected and nothing else is flagged.
    windows = registrations(drop=("reuse-record-selftest",))
    expect("windows-like absence told by CMake",
           flagged(windows, ("reuse-record-selftest",)), [])
    # The same absence without CMake saying so is a dropped registration.
    expect("reuse-record dropped on a UNIX configuration",
           flagged(windows), ["reuse-record-selftest"])
    # The decision does not excuse other rows.
    expect("other row dropped while reuse-record is excused",
           flagged(registrations(drop=("reuse-record-selftest",
                                       "deps-audit-vellum-drift-selftest")),
                   ("reuse-record-selftest",)),
           ["deps-audit-vellum-drift-selftest"])
    # The format closure is required whenever its sibling is registered...
    expect("format closure missing while its sibling is registered",
           flagged(registrations(drop=("format-core-public-headers-ui-free-closure",))),
           ["format-core-public-headers-ui-free-closure"])
    # ...and skipped only when the sibling is absent too (same conditions).
    expect("format closure and its sibling both absent",
           flagged(registrations(drop=("format-core-public-headers-ui-free-closure",),
                                 sibling=False)), [])
    # A string RESOURCE_LOCK must not satisfy the browser check either.
    browser = [{"name": "b", "properties": [
        {"name": "RESOURCE_LOCK", "value": "x" + BROWSER_LOCK}]}]
    failures, _, _ = audit(browser, [row("b")], (), ())
    if len(failures) != 1:
        raise SystemExit("detector self-check failed: string browser lock accepted")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True)
    parser.add_argument(
        "--not-registered", action="append", default=[], metavar="TEST",
        help="a test CMake did not register in this configuration, from the "
             "same variable that gates it (e.g. reuse-record-selftest without UNIX)")
    args = parser.parse_args()

    self_check()

    done = subprocess.run(
        ["ctest", "--test-dir", args.build_dir, "--show-only=json-v1"],
        capture_output=True, text=True, check=False,
    )
    if done.returncode != 0:
        print(f"could not read registrations from {args.build_dir}:", file=sys.stderr)
        print((done.stderr or done.stdout).strip(), file=sys.stderr)
        return 1
    tests = json.loads(done.stdout).get("tests", [])
    if len(tests) < MINIMUM_EXPECTED_TESTS:
        print(f"only {len(tests)} tests registered in {args.build_dir}; refusing to "
              f"report a clean result from a build this empty.", file=sys.stderr)
        return 1

    failures, skipped, checked = audit(
        tests, BROWSER_TESTS, LONG_TESTS, SERIAL_FIRST_TESTS, HEAVY_PYTHON_TESTS,
        set(args.not_registered))
    for line in skipped:
        print(f"skipped {line}")
    if failures:
        print(f"\n{len(failures)} scheduling contract violation(s):\n", file=sys.stderr)
        for line in failures:
            print(f"  {line}", file=sys.stderr)
        return 1
    if checked < MINIMUM_CHECKED_ROWS:
        print(f"only {checked} row(s) were registered here; refusing to report a clean "
              f"result that checked almost nothing.", file=sys.stderr)
        return 1
    print(f"{len(tests)} registrations; {checked} scheduling row(s) hold the contract.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
