#!/usr/bin/env python3
"""Every host probe under tools/ calls the shared launch guard first in main().

A probe started outside a cmux shell (under lldb, over ssh, detached from an
ssh session) is its own TCC responsible process, so an ad-hoc probe touching
/Volumes/* shows Daniel a Removable Volumes dialog after every rebuild. The
guard (tools/probe-guard/pulp_probe_guard.h) refuses those launches; this lint
keeps a new probe from shipping without it.

A source is a probe when it defines main() and either its file name contains
"probe" or it lives under a host-probe directory. Exempt sources carry a reason.

It also fails any tracked file that names an override for a self-responsible
probe (PULP_PROBE_ALLOW_SELF_RESPONSIBLE): the guard deliberately has none, and
an environment switch would become the casual bypass the guard exists to stop.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

SUFFIXES = {".c", ".cc", ".cpp", ".m", ".mm"}
PROBE_DIRS = ("tools/editor-open/", "tools/audio/host-probe/")
MAIN = re.compile(r"^\s*int\s+main\s*\(", re.MULTILINE)
GUARD_CALL = re.compile(r"\bPULP_PROBE_GUARD\s*\(\s*\)")
GUARD_INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s+"pulp_probe_guard\.h"', re.MULTILINE)

# Sources that match the probe rule but are not launched by hand against
# plug-ins or user files, each with why.
EXEMPT = {
    "tools/probe-guard/": (
        "the guard's own decision test: it calls the pure decision function and "
        "must run however ctest was launched"
    ),
    "tools/validation/sdk-smoke/": (
        "SDK consumer smoke programs: built against the installed SDK by "
        "consumer tests and run only by ctest, so they cannot see tools/probe-guard"
    ),
}


def is_probe(path: str, text: str) -> bool:
    if Path(path).suffix not in SUFFIXES or not path.startswith("tools/"):
        return False
    named = "probe" in Path(path).name or path.startswith(PROBE_DIRS)
    return named and MAIN.search(text) is not None


def exempt_reason(path: str) -> str | None:
    for prefix, reason in EXEMPT.items():
        if path.startswith(prefix):
            return reason
    return None


def problems_for(path: str, text: str) -> list[str]:
    if not is_probe(path, text) or exempt_reason(path):
        return []
    found = []
    if not GUARD_INCLUDE.search(text):
        found.append(f'{path}: does not include "pulp_probe_guard.h"')
    main = MAIN.search(text)
    if not GUARD_CALL.search(text, main.end() if main else 0):
        found.append(f"{path}: main() does not call PULP_PROBE_GUARD()")
    return found


SELF_OVERRIDE = "PULP_PROBE_ALLOW_SELF_RESPONSIBLE"
# Files that may name the retired override: the guard's test proves it is not
# read, and this lint and its test define the rule.
SELF_OVERRIDE_ALLOWED = {
    "tools/probe-guard/test_probe_guard.c",
    "tools/scripts/probe_guard_lint.py",
    "tools/scripts/test_probe_guard_lint.py",
}


def override_uses(repo: Path) -> list[str]:
    out = subprocess.run(
        ["git", "-C", str(repo), "grep", "-l", "-I", SELF_OVERRIDE],
        capture_output=True, text=True, encoding="utf-8", check=False,
    ).stdout.split()
    return [f"{p}: names {SELF_OVERRIDE}, which the probe guard deliberately does not honour"
            for p in out if p not in SELF_OVERRIDE_ALLOWED]


def tracked_sources(repo: Path) -> list[str]:
    out = subprocess.run(
        ["git", "-C", str(repo), "ls-files", "tools"],
        capture_output=True, text=True, encoding="utf-8", check=True,
    ).stdout.split()
    return [p for p in out if Path(p).suffix in SUFFIXES]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
    args = parser.parse_args(argv)
    sources = tracked_sources(args.repo)
    probes = 0
    problems: list[str] = []
    for path in sources:
        text = (args.repo / path).read_text(encoding="utf-8", errors="replace")
        if is_probe(path, text) and not exempt_reason(path):
            probes += 1
        problems += problems_for(path, text)
    problems += override_uses(args.repo)
    if probes == 0:
        # Control: the repository has guarded probes, so finding none means the
        # scan looked in the wrong place, not that everything is fine.
        print("probe_guard_lint: found no probe sources; refusing to report ok", file=sys.stderr)
        return 2
    if problems:
        print("probe_guard_lint: launch-guard problems:", file=sys.stderr)
        for problem in problems:
            print(f"  {problem}", file=sys.stderr)
        print('Add #include "pulp_probe_guard.h" and call PULP_PROBE_GUARD(); first in main(); '
              "link pulp-probe-guard (or pass -I tools/probe-guard).", file=sys.stderr)
        return 1
    print(f"probe_guard_lint: ok ({probes} guarded probe source(s))")
    return 0


if __name__ == "__main__":
    sys.exit(main())
