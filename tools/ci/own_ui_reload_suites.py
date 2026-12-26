#!/usr/bin/env python3
"""Run the script-reload suites of Pulp's own UI in full.

The required macOS job builds with Vellum's UI, which has no copy of these two
suites, and the required Linux job leaves out their slow cases. So only the
nightly runs them whole. A failing test there is informational, and a skipped
one looks like a pass; this check fails on both, and also when a suite is
missing, runs fewer cases than it has, or was built with Vellum's UI.

Delete this file and its nightly step with the last of Pulp's own UI.

Usage: own_ui_reload_suites.py BUILD_DIR
"""
from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys
import xml.etree.ElementTree as ET
from typing import NamedTuple


class Suite(NamedTuple):
    name: str
    program: str
    spec: tuple[str, ...]
    cases: int  # how many the suite has at least; raise it as cases are added


SUITES = (
    Suite("pulp-test-hot-reload", "test/pulp-test-group-view-widgets", ("-#", "[#test_hot_reload]"), 16),
    Suite("pulp-test-scripted-ui", "test/pulp-test-scripted-ui", (), 24),
)
OWN_UI = "PULP_UI_FROM_VELLUM_IN_TREE:BOOL=OFF"
# Both suites together take well under a minute; this ends a hung program.
TIMEOUT_SECONDS = 90


def judge(suite: Suite, exit_code: int, xml: str) -> tuple[str, list[str]]:
    """A one-line account of a finished run, and why it does not count."""
    try:
        root = ET.fromstring(xml)
    except ET.ParseError as error:
        return f"{suite.name}: no result", [f"{suite.name} ended with {exit_code} and no readable result ({error})"]
    passed, failed, skipped = [], [], []
    for case in root.iter("TestCase"):
        result = case.find("OverallResult")
        name = case.get("name", "?")
        if result is None or result.get("success") != "true":
            failed.append(name)
        elif result.get("skips", "0") != "0":
            skipped.append(name)
        else:
            passed.append(name)
    ran = len(passed) + len(failed) + len(skipped)
    problems = [f"{suite.name}: {what}: {', '.join(names)}"
                for what, names in (("failed", failed), ("skipped", skipped)) if names]
    if ran < suite.cases:
        problems.append(f"{suite.name}: ran {ran} cases, it has {suite.cases}")
    if exit_code != 0 and not problems:
        problems.append(f"{suite.name}: exit code {exit_code}")
    return f"{suite.name}: {len(passed)} passed, {len(failed)} failed, {len(skipped)} skipped", problems


def run(build: pathlib.Path) -> tuple[list[str], list[str]]:
    """Every suite's account and every problem found."""
    cache = build / "CMakeCache.txt"
    text = cache.read_text(encoding="utf-8", errors="replace") if cache.is_file() else ""
    if OWN_UI not in text.splitlines():
        return [], [f"{cache} does not say {OWN_UI}: this is not a build of Pulp's own UI"]
    accounts, problems = [], []
    for suite in SUITES:
        program = build / suite.program
        if not program.is_file():
            problems.append(f"{suite.name}: {program} was not built")
            continue
        try:
            done = subprocess.run([str(program.resolve()), *suite.spec, "--reporter", "xml"], capture_output=True,
                                  encoding="utf-8", errors="replace", timeout=TIMEOUT_SECONDS, check=False)
        except subprocess.TimeoutExpired:
            problems.append(f"{suite.name}: still running after {TIMEOUT_SECONDS} seconds")
            continue
        account, found = judge(suite, done.returncode, done.stdout)
        accounts.append(account)
        problems += found
    return accounts, problems


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("build", type=pathlib.Path)
    accounts, problems = run(parser.parse_args(argv).build)
    for line in accounts:
        print(line)
    for line in problems:
        print(f"::error::{line}")
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
