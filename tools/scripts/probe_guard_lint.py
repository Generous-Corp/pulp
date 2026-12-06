#!/usr/bin/env python3
"""Every host probe under tools/ calls the shared launch guard first in main().

A probe started outside a cmux shell (under lldb, over ssh, detached from an
ssh session) is its own TCC responsible process, so an ad-hoc probe touching
/Volumes/* shows Daniel a Removable Volumes dialog after every rebuild. The
guard (tools/probe-guard/pulp_probe_guard.h) refuses those launches; this lint
keeps a new probe from shipping without it.

A source is a probe when it defines main() and either its file name contains
"probe" or it lives under a host-probe directory. Exempt sources carry a reason.

It also fails a script under tools/ or test/ that launches a program under lldb
or xctrace (`lldb ... -- prog`, `xctrace record --launch`): the target becomes
its own responsible process, and when its executable sits on /Volumes, dyld asks
for Removable Volumes before main() runs, so the guard cannot help. A script
that attaches (`lldb -p`, `xctrace record --attach`) must check
`DevToolsSecurity -status` for "enabled" first, since attaching asks for
Developer Tools authorization when Developer Mode is off.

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


def is_probe(path: str, text: str) -> bool:
    if Path(path).suffix not in SUFFIXES or not path.startswith(SCAN_ROOT + "/"):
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
    if not GUARD_INCLUDE.search(strip_comments(text)):
        found.append(f'{path}: does not include "pulp_probe_guard.h"')
    if not guard_is_first_statement(text):
        found.append(f"{path}: PULP_PROBE_GUARD(); is not the first statement of main()")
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


LAUNCH_SCRIPT_SUFFIXES = {".sh", ".bash", ".zsh", ".py", ".cmake"}
LAUNCH_SCRIPT_ROOTS = ("tools/", "test/")
# Launching a program under lldb or xctrace makes it self-responsible, and a
# binary on /Volumes then prompts in dyld before main(); that is rejected
# outright. Attaching (`lldb -p`, `xctrace record --attach`) asks for Developer
# Tools authorization unless Developer Mode is enabled (m5s reports it disabled,
# 2026-12-05), so an attach is allowed only in a script that checks
# `DevToolsSecurity -status` for "enabled" first.
DEBUGGER_LAUNCH = re.compile(
    r"\blldb\b[^\n#]*\s--(?:\s|$)"
    r"|\bxctrace\b[^\n#]*--launch\b"
    r"|[\"']lldb[\"'][^\n\]]*[\"']--[\"']"
    r"|[\"']xctrace[\"'][^\n\]]*[\"']--launch[\"']"
)
DEBUGGER_ATTACH = re.compile(
    r"\blldb\b[^\n#]*\s(?:-p|--attach-pid|--attach-name|-n)\s"
    r"|\bxctrace\b[^\n#]*--attach\b"
    r"|[\"']lldb[\"'][^\n\]]*[\"'](?:-p|--attach-pid|--attach-name|-n)[\"']"
    r"|[\"']xctrace[\"'][^\n\]]*[\"']--attach[\"']"
)
# The script must ask whether Developer Mode is on and look for "enabled".
DEVTOOLS_STATUS = re.compile(r"DevToolsSecurity[\"',\s]+-status")
DEVTOOLS_ENABLED = re.compile(r"\benabled\b")


def checks_devtools(text: str) -> bool:
    return bool(DEVTOOLS_STATUS.search(text) and DEVTOOLS_ENABLED.search(text))
# This lint and its test name the forms they reject.
LAUNCH_ALLOWED = {
    "tools/scripts/probe_guard_lint.py",
    "tools/scripts/test_probe_guard_lint.py",
}


def is_launch_script(path: str) -> bool:
    name = Path(path).name
    return path.startswith(LAUNCH_SCRIPT_ROOTS) and (
        Path(path).suffix in LAUNCH_SCRIPT_SUFFIXES or name == "CMakeLists.txt")


def launch_problems(path: str, text: str) -> list[str]:
    if path in LAUNCH_ALLOWED or not is_launch_script(path):
        return []
    found = []
    devtools_checked = checks_devtools(text)
    for number, line in enumerate(text.splitlines(), 1):
        if DEBUGGER_LAUNCH.search(line):
            found.append(f"{path}:{number}: launches a program under lldb or xctrace; "
                         "measure in-process instead (Perfetto spans, footprint -p)")
        elif DEBUGGER_ATTACH.search(line) and not devtools_checked:
            found.append(f"{path}:{number}: attaches lldb or xctrace without first checking "
                         "`DevToolsSecurity -status` reports enabled; measure in-process instead")
    return found


def tracked_scripts(repo: Path) -> list[str]:
    out = subprocess.run(
        ["git", "-C", str(repo), "ls-files", "--", *LAUNCH_SCRIPT_ROOTS],
        capture_output=True, text=True, encoding="utf-8", check=True,
    ).stdout.split()
    return [p for p in out if is_launch_script(p)]


def tracked_sources(repo: Path) -> list[str]:
    out = subprocess.run(
        ["git", "-C", str(repo), "ls-files", "--", SCAN_ROOT],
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
    for path in tracked_scripts(args.repo):
        text = (args.repo / path).read_text(encoding="utf-8", errors="replace")
        problems += launch_problems(path, text)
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
