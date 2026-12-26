#!/usr/bin/env python3
"""Run an owner-gated physical probe and reject a CTest-style skip.

GPU proof tests may use return code 77 when a host has no usable adapter. That
is honest for the ordinary diagnostic lane, but a physical qualification
receipt is only admissible when the probe actually ran. This wrapper is used by
the owner-run required lane. It preserves ordinary failures and turns 77 into
a failure so a skipped probe cannot be counted as a qualification.
"""
from __future__ import annotations

import argparse
import subprocess
import sys


SKIP_RETURN_CODE = 77


def run_required(command: list[str]) -> int:
    if not command:
        raise ValueError("a probe command is required")
    completed = subprocess.run(command, check=False)
    if completed.returncode == SKIP_RETURN_CODE:
        print(
            "physical GPU proof skipped (exit 77); refusing qualification receipt",
            file=sys.stderr,
        )
        return 1
    return completed.returncode


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    command = args.command
    if command[:1] == ["--"]:
        command = command[1:]
    try:
        return run_required(command)
    except (OSError, ValueError) as error:
        print(f"required physical probe failed: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
