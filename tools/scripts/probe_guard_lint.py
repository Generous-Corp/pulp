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

# The lint reads every tracked source under tools/. Spelled "tools/." so the
# script-input recorder lists the whole tree as this lint's input, and a change
# anywhere under tools/ reruns it.
_SCAN_INPUT_ROOT = "tools/."
SCAN_ROOT = _SCAN_INPUT_ROOT.rstrip("/.")
SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".c++", ".m", ".mm"}
# Host probes that are not named *probe* live here.
PROBE_DIRS = ("tools/editor-open/",)
CANONICAL_HEADER = "tools/probe-guard/pulp_probe_guard.h"
# A probe must not redefine or undefine the guard (or its implementation).
GUARD_REDEFINE = re.compile(
    r"^\s*#\s*(?:define|undef)\s+(?:PULP_PROBE_GUARD|pulp_probe_guard_\w+)\b", re.MULTILINE)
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
    "tools/cli/": (
        "the pulp CLI and its GPU acceptance producers: they host no plug-ins, "
        "and scripts and CI run them unattended"
    ),
    "tools/validation/sdk-smoke/": (
        "SDK consumer smoke programs: built against the installed SDK by "
        "consumer tests and run only by ctest, so they cannot see tools/probe-guard"
    ),
}


def strip_comments(text: str) -> str:
    """`text` with C/C++/ObjC comments blanked (newlines kept), strings intact."""
    out: list[str] = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(ch if ch == "\n" else " " for ch in text[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def blank_strings(text: str) -> str:
    """`text` with string and character literals replaced by spaces."""
    return re.sub(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'',
                  lambda m: " " * len(m.group(0)), text)


GUARD_FIRST = re.compile(r"\{\s*PULP_PROBE_GUARD\s*\(\s*\)\s*;")


def guard_is_first_statement(text: str) -> bool:
    """PULP_PROBE_GUARD(); is the first statement of main()'s body.

    Comments and string literals are blanked first, so a guard named only in a
    comment or a string does not count, and any statement before it (a side
    effect that would run unguarded) fails the check.
    """
    code = blank_strings(strip_comments(text))
    main = MAIN.search(code)
    if not main:
        return False
    i = code.index("(", main.start())
    depth = 0
    while i < len(code):
        if code[i] == "(":
            depth += 1
        elif code[i] == ")":
            depth -= 1
            if depth == 0:
                break
        i += 1
    return GUARD_FIRST.match(code, code.index("{", i)) is not None if "{" in code[i:] else False


def looks_like_probe(path: str) -> bool:
    """A probe by location: its file name or any directory in its path names a
    probe (`*probe*`, `host-probe/`), or it lives in a host-probe directory."""
    parts = path.split("/")
    return (any("probe" in part for part in parts) or path.startswith(PROBE_DIRS))


def is_probe(path: str, text: str) -> bool:
    if Path(path).suffix not in SUFFIXES or not path.startswith(SCAN_ROOT + "/"):
        return False
    return looks_like_probe(path) and MAIN.search(text) is not None


def exempt_reason(path: str) -> str | None:
    for prefix, reason in EXEMPT.items():
        if path.startswith(prefix):
            return reason
    return None


def problems_for(path: str, text: str) -> list[str]:
    if not is_probe(path, text) or exempt_reason(path):
        return []
    found = []
    if not GUARD_INCLUDE.search(strip_comments(text)):
        found.append(f'{path}: does not include "pulp_probe_guard.h"')
    if not guard_is_first_statement(text):
        found.append(f"{path}: PULP_PROBE_GUARD(); is not the first statement of main()")
    if GUARD_REDEFINE.search(strip_comments(text)):
        found.append(f"{path}: redefines or undefines the probe guard")
    return found


def shadow_headers(paths: list[str]) -> list[str]:
    """Any tracked pulp_probe_guard.h other than the canonical one. A quoted
    include searches the including file's directory first, so a copy beside a
    probe would replace the real guard without the lint seeing it."""
    return [f"{p}: shadows {CANONICAL_HEADER}; there must be exactly one guard header"
            for p in paths
            if Path(p).name == "pulp_probe_guard.h" and p != CANONICAL_HEADER]


SELF_OVERRIDE = "PULP_PROBE_ALLOW_SELF_RESPONSIBLE"
# Files that may name the retired override: the guard's test proves it is not
# read, and this lint and its test define the rule.
SELF_OVERRIDE_ALLOWED = {
    "tools/probe-guard/test_probe_guard.c",
    "tools/scripts/probe_guard_lint.py",
    "tools/scripts/test_probe_guard_lint.py",
}


class LintError(RuntimeError):
    """The lint could not read the repository; it must not report ok."""


def override_uses(repo: Path) -> list[str]:
    result = subprocess.run(
        ["git", "-C", str(repo), "grep", "-l", "-I", SELF_OVERRIDE],
        capture_output=True, text=True, encoding="utf-8", check=False,
    )
    # git grep exits 1 for "no match"; anything else is an error, not a pass.
    if result.returncode not in (0, 1):
        raise LintError(f"git grep failed ({result.returncode}): {result.stderr.strip()}")
    out = result.stdout.split()
    return [f"{p}: names {SELF_OVERRIDE}, which the probe guard deliberately does not honour"
            for p in out if p not in SELF_OVERRIDE_ALLOWED]


def tracked_sources(repo: Path) -> list[str]:
    out = subprocess.run(
        ["git", "-C", str(repo), "ls-files", "--", SCAN_ROOT],
        capture_output=True, text=True, encoding="utf-8", check=True,
    ).stdout.split()
    return [p for p in out if Path(p).suffix in SUFFIXES]


def tracked_guard_headers(repo: Path) -> list[str]:
    result = subprocess.run(
        ["git", "-C", str(repo), "ls-files", "--", "*pulp_probe_guard.h"],
        capture_output=True, text=True, encoding="utf-8", check=False,
    )
    if result.returncode != 0:
        raise LintError(f"git ls-files failed ({result.returncode}): {result.stderr.strip()}")
    return result.stdout.split()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[2])
    args = parser.parse_args(argv)
    try:
        return run(args.repo)
    except (LintError, subprocess.CalledProcessError, OSError) as error:
        print(f"probe_guard_lint: could not read the repository, refusing to report ok: {error}",
              file=sys.stderr)
        return 2


def run(repo: Path) -> int:
    sources = tracked_sources(repo)
    probes = 0
    problems: list[str] = []
    for path in sources:
        text = (repo / path).read_text(encoding="utf-8", errors="replace")
        if is_probe(path, text) and not exempt_reason(path):
            probes += 1
        problems += problems_for(path, text)
    problems += override_uses(repo)
    problems += shadow_headers(tracked_guard_headers(repo))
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
