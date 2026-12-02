#!/usr/bin/env python3
"""Fail when a header's include closure, as a PULP_FORMAT_LEGACY_VIEW=0 compile
sees it, reaches Pulp's UI layer (pulp/view, pulp/canvas, pulp/render) or a
Vellum header.

The closure comes from the compiler's own preprocessor (`-E -MM -MG`), so
every conditional form, comment and include spelling is read exactly as a
build reads it, and no translation unit is compiled. `-MG` lists an include
the search path cannot resolve under the name it was written with, so a
header that would not even be found is still classified rather than lost.

    ui_free_header_closure.py --compiler <c++> --header <path>
        [--include-dir <dir>]... [--define NAME[=VALUE]]... [--flag <arg>]...

Exit codes: 0 the closure is UI-free; 1 it reaches a UI or Vellum header
(each is named); 2 the check could not run (no compiler, no header, or the
preprocessor failed), so there is no verdict.
"""

from __future__ import annotations

import argparse
import os
import shlex
import shutil
import subprocess
import sys

UI_PREFIXES = ("pulp/view/", "pulp/canvas/", "pulp/render/")
VELLUM_PREFIX = "vellum/"


def dependencies(make_rule: str) -> list[str]:
    """The prerequisites of the one make rule `-MM -MT x` prints."""
    joined = make_rule.replace("\\\n", " ")
    _target, _sep, prereqs = joined.partition(":")
    out = []
    token = ""
    escaped = False
    for ch in prereqs:
        if escaped:
            token += ch
            escaped = False
        elif ch == "\\":
            escaped = True
        elif ch.isspace():
            if token:
                out.append(token)
            token = ""
        else:
            token += ch
    if token:
        out.append(token)
    return out


def classify(dep: str, include_dirs: list[str]) -> str | None:
    """The UI or Vellum spelling `dep` is reached as, or None."""
    candidates = [dep.replace(os.sep, "/")]
    if os.path.isabs(dep):
        real = os.path.realpath(dep)
        for root in include_dirs:
            root_real = os.path.realpath(root)
            if real.startswith(root_real.rstrip("/") + "/"):
                candidates.append(os.path.relpath(real, root_real).replace(os.sep, "/"))
    for name in candidates:
        if name.startswith(UI_PREFIXES) or name.startswith(VELLUM_PREFIX):
            return name
        for marker in UI_PREFIXES + (VELLUM_PREFIX,):
            if f"/include/{marker}" in name:
                return name[name.index("/include/") + len("/include/"):]
    return None


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--header", required=True)
    parser.add_argument("--include-dir", action="append", default=[])
    parser.add_argument("--define", action="append", default=[])
    parser.add_argument("--flag", action="append", default=[])
    args = parser.parse_args(argv[1:])

    compiler = shutil.which(args.compiler) or (args.compiler if os.path.isfile(args.compiler) else None)
    if compiler is None:
        print(f"FAIL: compiler not found: {args.compiler}; no verdict", file=sys.stderr)
        return 2
    header = os.path.abspath(args.header)
    if not os.path.isfile(header):
        print(f"FAIL: header not found: {header}; no verdict", file=sys.stderr)
        return 2
    include_dirs = [d for d in args.include_dir if d]

    command = [compiler, "-x", "c++", "-std=c++20", "-E", "-MM", "-MG", "-MT", "x",
               "-DPULP_FORMAT_LEGACY_VIEW=0"]
    command += [f"-D{d}" for d in args.define if d and not d.startswith("PULP_FORMAT_LEGACY_VIEW")]
    command += [f"-I{d}" for d in include_dirs]
    command += [f for f in args.flag if f]
    command.append(header)
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", check=False)
    if result.returncode != 0:
        print(f"FAIL: the preprocessor failed ({result.returncode}); no verdict\n"
              f"  {shlex.join(command)}\n{result.stderr}", file=sys.stderr)
        return 2
    deps = dependencies(result.stdout)
    if os.path.realpath(header) not in {os.path.realpath(d) for d in deps if os.path.isabs(d)}:
        print(f"FAIL: the dependency list does not name {header}; the output is not "
              f"what this check reads, so there is no verdict:\n{result.stdout}", file=sys.stderr)
        return 2
    reached = sorted({name for name in (classify(d, include_dirs) for d in deps) if name})
    if reached:
        print(f"FAIL: {header} reaches {', '.join(reached)} with PULP_FORMAT_LEGACY_VIEW=0",
              file=sys.stderr)
        return 1
    print(f"ok: {header} reaches no UI header with PULP_FORMAT_LEGACY_VIEW=0 "
          f"({len(deps)} files in its closure)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
