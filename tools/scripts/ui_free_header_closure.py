#!/usr/bin/env python3
"""Fail when a header's include closure, as a PULP_FORMAT_LEGACY_VIEW=0 compile
sees it, reaches Pulp's UI layer (pulp/view, pulp/canvas, pulp/render) or a
Vellum header.

The closure comes from the compiler's own preprocessor (`-E -M`), so every
conditional form, comment and include spelling is read exactly as a build
reads it, headers found through system include directories (-isystem, the
SDK) are listed with the rest, and no translation unit is compiled. An include
the search path cannot resolve stops the preprocessor; that is reported as
inconclusive, naming the include, because the part of the graph behind it was
never read, and so is any dependency entry that names no file.

The preprocessor runs with the arguments the configuration builds with: the
include directories, definitions and flags (the toolchain and configuration
flags, the target's compile options, its language standard, the sysroot), in
that order, and then the legacy-view override `-UPULP_FORMAT_LEGACY_VIEW
-DPULP_FORMAT_LEGACY_VIEW=0` last, so nothing earlier can turn the legacy view
back on. With no `-std=` among the flags the check uses C++20.

Each dependency is classified by the name it has under the search directory
it was found in, as the compiler reports its search list (`-v`): every -I,
-isystem, sysroot and framework directory, wherever it lives and whatever it is
called. A header named by its path (.../pulp/view/...) is caught as well.

    ui_free_header_closure.py --compiler <c++> --header <path> [--header <path>]...
        [--include-dir <dir>]... [--define NAME[=VALUE]]... [--flag <arg>]...

With more than one --header the closure is read once, through a temporary
header that includes each of them; every one must appear in the dependency
list, or there is no verdict. Naming the headers rather than a generated
aggregate keeps the check's inputs in the source tree.

Exit codes: 0 the closure is UI-free; 1 it reaches a UI or Vellum header
(each is named); 2 the check could not read the whole closure (no compiler,
no header, an unresolved include, or another preprocessor failure), so there
is no verdict.
"""

from __future__ import annotations

import argparse
import os
import re
import shlex
import shutil
import subprocess
import tempfile
import sys

UI_PREFIXES = ("pulp/view/", "pulp/canvas/", "pulp/render/")
VELLUM_PREFIX = "vellum/"
FRAMEWORK_SUFFIX = " (framework directory)"
LEGACY_VIEW_OVERRIDE = ["-UPULP_FORMAT_LEGACY_VIEW", "-DPULP_FORMAT_LEGACY_VIEW=0"]


def search_roots(verbose: str) -> list[tuple[str, bool]]:
    """The search directories a `-v` run reports, each with whether it is a
    framework directory, in search order."""
    roots: list[tuple[str, bool]] = []
    reading = False
    for line in verbose.splitlines():
        if line.startswith("#include ") and line.endswith("search starts here:"):
            reading = True
        elif line.startswith("End of search list."):
            reading = False
        elif reading and line.startswith(" "):
            entry = line.strip()
            framework = entry.endswith(FRAMEWORK_SUFFIX)
            if framework:
                entry = entry[: -len(FRAMEWORK_SUFFIX)]
            roots.append((entry, framework))
    return roots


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


def spellings(dep: str, roots: list[tuple[str, bool]]) -> list[str]:
    """`dep` as written, then as named under each search root holding it; a
    framework's Name.framework/Headers/x.h is named Name/x.h."""
    candidates = [dep.replace(os.sep, "/")]
    real = os.path.realpath(dep)
    for root, framework in roots:
        root_real = os.path.realpath(root).rstrip("/")
        if not real.startswith(root_real + "/"):
            continue
        rel = real[len(root_real) + 1:].replace(os.sep, "/")
        if framework:
            name, sep, rest = rel.partition("/")
            if sep and name.endswith(".framework") and rest.startswith(("Headers/", "PrivateHeaders/")):
                rel = name[: -len(".framework")] + "/" + rest.partition("/")[2]
        candidates.append(rel)
        candidates.append(rel.lower())
    return candidates


def classify(dep: str, roots: list[tuple[str, bool]] | list[str]) -> str | None:
    """The UI or Vellum spelling `dep` is reached as, or None."""
    pairs = [(r, False) if isinstance(r, str) else r for r in roots]
    for name in spellings(dep, pairs):
        if name.startswith(UI_PREFIXES) or name.startswith(VELLUM_PREFIX):
            return name
        # A header reached through any search directory, -isystem and the SDK
        # included, names its layer by its path: .../pulp/view/..., or a Vellum
        # header under an include directory.
        for marker in UI_PREFIXES:
            if f"/{marker}" in name:
                return name[name.index(f"/{marker}") + 1:]
        if f"/include/{VELLUM_PREFIX}" in name:
            return name[name.index("/include/") + len("/include/"):]
    return None


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--header", action="append", required=True)
    parser.add_argument("--include-dir", action="append", default=[])
    parser.add_argument("--define", action="append", default=[])
    parser.add_argument("--flag", action="append", default=[])
    args = parser.parse_args(argv[1:])

    compiler = shutil.which(args.compiler) or (args.compiler if os.path.isfile(args.compiler) else None)
    if compiler is None:
        print(f"FAIL: compiler not found: {args.compiler}; no verdict", file=sys.stderr)
        return 2
    headers = [os.path.abspath(h) for h in args.header if h]
    missing_headers = [h for h in headers if not os.path.isfile(h)]
    if not headers or missing_headers:
        print(f"FAIL: header not found: {', '.join(missing_headers) or '(none given)'}; no verdict",
              file=sys.stderr)
        return 2
    if len(headers) == 1:
        return check(compiler, headers[0], headers, args)
    with tempfile.TemporaryDirectory(prefix="ui-free-closure-") as temp:
        aggregate = os.path.join(temp, f"{len(headers)}_headers.hpp")
        with open(aggregate, "w", encoding="utf-8") as out:
            out.writelines(f'#include "{h}"\n' for h in headers)
        return check(compiler, aggregate, headers, args)


def check(compiler: str, header: str, requested: list[str], args: argparse.Namespace) -> int:
    """Read `header`'s closure; every path in `requested` must be in it."""
    include_dirs = [d for d in args.include_dir if d]
    flags = [f for f in args.flag if f]

    command = [compiler, "-x", "c++"]
    if not any(f.startswith(("-std=", "/std:")) for f in flags):
        command.append("-std=c++20")
    command += [f"-I{d}" for d in include_dirs]
    command += [f"-D{d}" for d in args.define if d]
    command += flags
    command += LEGACY_VIEW_OVERRIDE
    command += ["-E", "-M", "-MT", "x", "-v", header]
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", check=False)
    if result.returncode != 0:
        missing = re.findall(r"'([^']+)' file not found|fatal error: ([^:\n]+): No such file",
                             result.stderr)
        names = sorted({a or b for a, b in missing})
        if names:
            print(f"INCONCLUSIVE: {header}: unresolved include(s) {', '.join(names)}; "
                  "the closure behind them was not read, so there is no verdict\n"
                  f"{result.stderr}", file=sys.stderr)
        else:
            print(f"FAIL: the preprocessor failed ({result.returncode}); no verdict\n"
                  f"  {shlex.join(command)}\n{result.stderr}", file=sys.stderr)
        return 2
    deps = dependencies(result.stdout)
    roots = search_roots(result.stderr)
    if not roots:
        print(f"FAIL: the preprocessor reported no search list (-v); the dependencies "
              f"cannot be classified, so there is no verdict\n{result.stderr}", file=sys.stderr)
        return 2
    read = {os.path.realpath(d) for d in deps if os.path.isabs(d)}
    absent = [h for h in [header, *requested] if os.path.realpath(h) not in read]
    if absent:
        print(f"FAIL: the dependency list does not name {', '.join(absent)}; the output is not "
              f"what this check reads, so there is no verdict:\n{result.stdout}", file=sys.stderr)
        return 2
    # -M without -MG lists only files the preprocessor opened. Every entry must
    # name a file that exists: one that does not was never read, so the graph
    # behind it is unknown.
    unresolved = sorted(d for d in deps if not os.path.isfile(d))
    if unresolved:
        print(f"INCONCLUSIVE: {header}: unresolved dependencies {', '.join(unresolved)}; "
              "no verdict", file=sys.stderr)
        return 2
    reached = sorted({name for name in (classify(d, roots) for d in deps) if name})
    if reached:
        print(f"FAIL: {header} reaches {', '.join(reached)} with PULP_FORMAT_LEGACY_VIEW=0",
              file=sys.stderr)
        return 1
    subject = header if len(requested) == 1 else f"{len(requested)} headers"
    print(f"ok: {subject} reach{'es' if len(requested) == 1 else ''} no UI header with "
          f"PULP_FORMAT_LEGACY_VIEW=0 ({len(deps)} files in the closure)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
