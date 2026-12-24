#!/usr/bin/env python3
"""Run the tools Python unittest suites against real and future wall clocks."""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HELPER = Path(__file__).with_name("future_clock_sitecustomize.py")
SUITES = (ROOT / "tools" / "ci", ROOT / "tools" / "scripts")
OFFSET_SECONDS = 30 * 24 * 60 * 60


def _command(suite: Path, shifted: bool) -> tuple[list[str], dict[str, str]]:
    relative = suite.relative_to(ROOT).as_posix()
    env = dict(os.environ)
    if not shifted:
        return [sys.executable, "-I", "-m", "unittest", "discover", "-s", relative, "-p", "test_*.py"], env
    bootstrap = (
        "import sys; sys.path.insert(0, %r); import future_clock_sitecustomize; "
        "from unittest import TestProgram; TestProgram(module=None)" % str(HELPER.parent)
    )
    env["PULP_TEST_CLOCK_OFFSET_SECONDS"] = str(OFFSET_SECONDS)
    return [sys.executable, "-I", "-c", bootstrap, "discover", "-s", relative, "-p", "test_*.py"], env


def run_suite(suite: Path, shifted: bool) -> int:
    command, env = _command(suite, shifted)
    label = f"{suite.relative_to(ROOT)} ({'future' if shifted else 'real'} clock)"
    print(f"== {label} ==", flush=True)
    result = subprocess.run(command, cwd=ROOT, env=env)
    return result.returncode


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suite", choices=("ci", "scripts", "all"), default="all")
    args = parser.parse_args(argv)
    suites = [suite for suite in SUITES if args.suite == "all" or suite.name == args.suite]
    for suite in suites:
        if run_suite(suite, shifted=False):
            print(f"FAIL: {suite.relative_to(ROOT)} fails at the real clock", file=sys.stderr)
            return 1
        if run_suite(suite, shifted=True):
            print(
                f"FAIL: {suite.relative_to(ROOT)} passes at the real clock but fails 30 days ahead",
                file=sys.stderr,
            )
            return 1
    print("future-clock canary: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
