#!/usr/bin/env python3
"""Run the A2 identity prerequisite and required probe as one fail-closed lane.

CTest fixture propagation can omit a test when its prerequisite is skipped.
The owner-run A2 qualification lane must execute the identity check explicitly
so a missing or invalid provider cannot make the qualification disappear.
"""
from __future__ import annotations

import subprocess
import sys


SKIP_RETURN_CODE = 77


def _qualification_code(returncode: int) -> int:
    """Convert CTest's skip code into a hard failure for this lane."""
    return 1 if returncode == SKIP_RETURN_CODE else returncode


def run_required(identity_command: list[str], probe_command: list[str]) -> int:
    if not identity_command:
        raise ValueError("an identity prerequisite command is required")
    if not probe_command:
        raise ValueError("a probe command is required")

    identity = subprocess.run(identity_command, check=False)
    if identity.returncode != 0:
        print(
            "A2 provider identity prerequisite failed; refusing qualification receipt",
            file=sys.stderr,
        )
        return _qualification_code(identity.returncode)

    probe = subprocess.run(probe_command, check=False)
    if probe.returncode == SKIP_RETURN_CODE:
        print(
            "physical GPU proof skipped (exit 77); refusing qualification receipt",
            file=sys.stderr,
        )
    return _qualification_code(probe.returncode)


def main(argv: list[str] | None = None) -> int:
    # The child commands intentionally contain their own options, including
    # values that begin with ``-``.  argparse cannot delimit two arbitrary
    # command vectors with ``nargs='+'`` without trying to parse those child
    # options itself, so split at the explicit --probe boundary.
    args = list(sys.argv[1:] if argv is None else argv)
    if len(args) < 3 or args[0] != "--identity" or "--probe" not in args[1:]:
        print(
            "usage: require_gpu_a2.py --identity <command...> --probe <command...>",
            file=sys.stderr,
        )
        return 2
    probe_index = args.index("--probe", 1)
    identity_command = args[1:probe_index]
    probe_command = args[probe_index + 1 :]
    try:
        return run_required(identity_command, probe_command)
    except (OSError, ValueError) as error:
        print(f"required A2 qualification failed: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
