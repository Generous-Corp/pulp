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
        [--include-dir <dir>]... [--define NAME[=VALUE]]... [--flag=<arg>]...

    Each header must be below one of the supplied --include-dir paths (or a
    matching --include-dir-file entry), so the checker can reproduce its
    angle-bracket spelling.

    With more than one --header each header is read in its own translation
    unit; this prevents macros and include guards from one header hiding the
    closure of another. Every requested header must appear in its own
    dependency list, or there is no verdict. Naming the headers rather than a
    generated aggregate keeps the check's inputs in the source tree.

Exit codes: 0 the closure is UI-free; 1 it reaches a UI or Vellum header
(each is named); 2 the check could not read the whole closure (no compiler,
no header, an unresolved include, or another preprocessor failure), so there
is no verdict.
"""

from __future__ import annotations

import argparse
import functools
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

UI_PREFIXES = ("pulp/view/", "pulp/canvas/", "pulp/render/")
VELLUM_PREFIX = "vellum/"
FRAMEWORK_SUFFIX = " (framework directory)"
LEGACY_VIEW_OVERRIDE = ["-UPULP_FORMAT_LEGACY_VIEW", "-DPULP_FORMAT_LEGACY_VIEW=0"]


def _search_roots(verbose: str) -> tuple[list[tuple[str, bool]], bool]:
    """The search directories a `-v` run reports, each with whether it is a
    framework directory, in search order."""
    roots: list[tuple[str, bool]] = []
    reading = False
    started = False
    ended = False
    malformed = False
    for line in verbose.splitlines():
        if line == '#include "..." search starts here:':
            if started or ended:
                malformed = True
            reading = True
        elif line == "#include <...> search starts here:":
            if started or ended:
                malformed = True
            reading = True
            started = True
        elif line == "End of search list.":
            if not started or ended or not reading:
                malformed = True
            reading = False
            ended = True
        elif line.startswith("#include ") and "search starts here" in line:
            # A diagnostic that resembles a search-list marker but is not the
            # compiler's complete marker must not be accepted as a list.
            malformed = True
        elif reading and line.startswith(" "):
            entry = line.strip()
            framework = entry.endswith(FRAMEWORK_SUFFIX)
            if framework:
                entry = entry[: -len(FRAMEWORK_SUFFIX)]
            if not entry:
                malformed = True
            else:
                roots.append((entry, framework))
        elif reading:
            # Once a marker opens, every line through the closing marker must
            # be an indented search directory. Silently skipping diagnostics
            # here could turn a truncated or interleaved report into a clean
            # verdict.
            malformed = True
    return roots, started and ended and not malformed


def search_roots(verbose: str) -> list[tuple[str, bool]]:
    """The search roots, retained as a small parsing helper for self-tests."""
    return _search_roots(verbose)[0]


def _dependency_tokens(make_rule: str) -> list[str] | None:
    """Parse the prerequisites, or return None for an unfinished rule."""
    if make_rule.rstrip().endswith("\\"):
        return None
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
    if escaped:
        return None
    if token:
        out.append(token)
    return out


def dependencies(make_rule: str) -> list[str]:
    """The prerequisites of the one make rule `-M -MT x` prints."""
    return _dependency_tokens(make_rule) or []


def dependency_rule(make_rule: str) -> tuple[str, list[str]] | None:
    """Parse the complete make rule and retain its dependency target."""
    lines = make_rule.splitlines()
    if not lines:
        return None
    # `-M` may wrap one rule, but every physical line except the last must be
    # explicitly continued. Continuation lines emitted by make syntax are
    # indented; an unindented line is a second rule or compiler chatter, never
    # a prerequisite of the first one.
    for index, line in enumerate(lines[:-1]):
        if not line.rstrip().endswith("\\"):
            return None
        if index + 1 >= len(lines) or not lines[index + 1].startswith((" ", "\t")):
            return None
    if len(lines) > 1 and not lines[-1].startswith((" ", "\t")):
        return None
    parsed_dependencies = _dependency_tokens(make_rule)
    if parsed_dependencies is None:
        return None
    joined = make_rule.replace("\\\n", " ").rstrip("\r\n")
    if "\n" in joined or "\r" in joined:
        return None
    target, sep, prereqs = joined.partition(":")
    if not sep:
        return None
    target = target.strip()
    if not target:
        return None
    return target, parsed_dependencies


def _relative(path: str, root: str) -> str | None:
    """Return a lexical relative path, without following symlinks."""
    path = os.path.abspath(os.path.normpath(path))
    root = os.path.abspath(os.path.normpath(root))
    try:
        if os.path.commonpath((path, root)) != root:
            return None
    except ValueError:
        return None
    return os.path.relpath(path, root).replace(os.sep, "/")


def _framework_spelling(rel: str) -> str:
    """Collapse both flat and versioned Apple framework header layouts."""
    match = re.match(
        r"^(?P<name>[^/]+\.framework)/(?:Versions/[^/]+/)?"
        r"(?:Headers|PrivateHeaders)/(?P<rest>.+)$",
        rel,
        re.IGNORECASE,
    )
    if match:
        return f"{match.group('name')[:-len('.framework')]}/{match.group('rest')}"
    return rel


_FRAMEWORK_ANYWHERE = re.compile(
    r"(?:^|/)(?P<name>[^/]+)\.framework/(?:Versions/[^/]+/)?"
    r"(?:Headers|PrivateHeaders)/(?P<rest>.+)$",
    re.IGNORECASE,
)

_VELLUM_LAYOUT_ANYWHERE = re.compile(
    r"(?:^|/)(?:include|Headers|PrivateHeaders)/vellum/(?P<rest>.+)$",
    re.IGNORECASE,
)


def _framework_in_path(path: str) -> str | None:
    """Name a header under any Name.framework/(Versions/V/)Headers/ directory,
    wherever that directory sits, as Name/rest."""
    match = _FRAMEWORK_ANYWHERE.search(path)
    return f"{match.group('name')}/{match.group('rest')}" if match else None


def _vellum_in_path(path: str) -> str | None:
    """Name Vellum headers under common include and framework header layouts."""
    match = _VELLUM_LAYOUT_ANYWHERE.search(path)
    return f"vellum/{match.group('rest')}" if match else None


# One run resolves the same search roots and closure headers for every header
# it checks (about a thousand files, a few dozen roots, well over a hundred
# headers), and resolving them was nearly all of its time. The tree does not
# change during a run, so each path is resolved once.
_realpath = functools.lru_cache(maxsize=None)(os.path.realpath)


def spellings(dep: str, roots: list[tuple[str, bool]]) -> list[str]:
    """`dep` as written, then as named under each search root holding it; a
    framework's Name.framework/Headers/x.h is named Name/x.h."""
    real = _realpath(dep).replace(os.sep, "/")
    candidates = [os.path.abspath(os.path.normpath(dep)).replace(os.sep, "/"),
                  real, dep.replace(os.sep, "/")]
    # A framework header reached by a direct path or an alias, with no
    # framework search root reported for it, still names its layer.
    for candidate in list(candidates):
        framework_name = _framework_in_path(candidate)
        if framework_name:
            candidates.append(framework_name)
            candidates.append(framework_name.lower())
        vellum_name = _vellum_in_path(candidate)
        if vellum_name:
            candidates.append(vellum_name)
    for root, framework in roots:
        for candidate, candidate_root in (
            (dep, root),
            (real, _realpath(root)),
            (dep, _realpath(root)),
            (real, root),
        ):
            rel = _relative(candidate, candidate_root)
            if rel is None:
                continue
            if framework:
                rel = _framework_spelling(rel)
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
        vellum_match = _VELLUM_LAYOUT_ANYWHERE.search(name)
        if vellum_match:
            return f"vellum/{vellum_match.group('rest')}"
    return None


def compile_include_context(database: str, target: str, config: str) -> tuple[list[str], list[str], list[str]]:
    """Read include order and classification emitted for the actual target.

    Imported SYSTEM and consumer NO_SYSTEM_FROM_IMPORTED are generator
    semantics, not INTERFACE_SYSTEM_INCLUDE_DIRECTORIES entries. The compile
    database preserves both, including conditional and transitive imports.
    Refuse heterogeneous source contexts instead of choosing a safe subset.
    Clang/GCC search all -I directories before all -isystem directories,
    regardless of option interleaving. Replay all search options in their
    original order because -F and -I share an order-sensitive search group.
    """
    with open(database, encoding="utf-8") as stream:
        entries = json.load(stream)
    contexts = []
    marker = f"/CMakeFiles/{target}.dir/"
    for entry in entries:
        argv = entry.get("arguments") or shlex.split(entry["command"])
        output = entry.get("output", "")
        if not output and "-o" in argv:
            output = argv[argv.index("-o") + 1]
        if marker not in "/" + output.replace(os.sep, "/"):
            continue
        configurations = [arg.split("=", 1)[1].strip('"') for arg in argv
                          if arg.startswith("-DCMAKE_INTDIR=")]
        if configurations and configurations != [config]:
            continue
        includes, systems, search_args = [], [], []
        index = 0
        while index < len(argv):
            arg = argv[index]
            if arg.startswith("@") or arg.startswith(("-iquote", "-idirafter")):
                raise ValueError(f"unsupported include context argument: {arg}")
            for prefix in ("-iframeworkwithsysroot", "-iframework", "-F"):
                if arg.startswith(prefix):
                    value = arg[len(prefix):]
                    if not value:
                        index += 1
                        value = argv[index]
                    # withsysroot paths deliberately remain relative to the
                    # compiler's SDK; ordinary relative paths use the recorded
                    # compile working directory, not the checker's cwd.
                    if prefix != "-iframeworkwithsysroot" and not os.path.isabs(value):
                        value = os.path.join(entry["directory"], value)
                    search_args.extend((prefix, value))
                    break
            for prefix, dest in (("-isystem", systems), ("-I", includes)):
                if arg.startswith(prefix):
                    value = arg[len(prefix):]
                    if not value:
                        index += 1
                        value = argv[index]
                    if not os.path.isabs(value):
                        value = os.path.join(entry["directory"], value)
                    dest.append(os.path.normpath(value))
                    search_args.extend((prefix, os.path.normpath(value)))
                    break
            index += 1
        contexts.append((includes, systems, search_args))
    if not contexts:
        raise ValueError(f"no compile context for {target} ({config}) in {database}")
    if any(context != contexts[0] for context in contexts[1:]):
        raise ValueError(f"source-dependent include contexts for {target}; no single closure context")
    return contexts[0]


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--header", action="append", required=True)
    parser.add_argument("--include-dir", action="append", default=[])
    parser.add_argument("--include-dir-file", action="append", default=[])
    parser.add_argument("--define", action="append", default=[])
    parser.add_argument("--flag", action="append", default=[])
    parser.add_argument("--system-include-dir", action="append", default=[])
    parser.add_argument("--system-include-dir-file", action="append", default=[])
    parser.add_argument("--compile-commands")
    parser.add_argument("--compile-target")
    parser.add_argument("--compile-config", default="")
    parser.add_argument("--arch", action="append", default=[])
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
    def file_entries(paths: list[str]) -> list[str] | None:
        entries: list[str] = []
        for path in paths:
            try:
                with open(path, encoding="utf-8") as stream:
                    entries.extend(line.strip() for line in stream if line.strip())
            except OSError as exc:
                print(f"FAIL: could not read argument file {path}: {exc}; no verdict",
                      file=sys.stderr)
                return None
        return entries

    include_file_entries = file_entries(args.include_dir_file)
    system_file_entries = file_entries(args.system_include_dir_file)
    if include_file_entries is None or system_file_entries is None:
        return 2
    include_dirs = [*args.include_dir, *include_file_entries]
    system_dirs = [*args.system_include_dir, *system_file_entries]
    if args.compile_commands or args.compile_target:
        try:
            if not args.compile_commands or not args.compile_target:
                raise ValueError("compile database and target must be supplied together")
            include_dirs, system_dirs, args.search_args = compile_include_context(
                args.compile_commands, args.compile_target, args.compile_config)
            # The compile database is authoritative for search paths. Keep
            # non-search options, but avoid replaying a second, reordered copy.
            remaining_flags = []
            index = 0
            while index < len(args.flag):
                flag = args.flag[index]
                prefix = next((p for p in ("-iframeworkwithsysroot", "-iframework",
                                           "-isystem", "-I", "-F")
                               if flag.startswith(p)), None)
                if prefix is None:
                    remaining_flags.append(flag)
                elif flag == prefix:
                    index += 1
                    if index >= len(args.flag):
                        raise ValueError(f"missing search path after {flag}")
                index += 1
            args.flag = remaining_flags
        except (OSError, ValueError, KeyError, IndexError, TypeError) as exc:
            print(f"FAIL: could not read effective include context: {exc}; no verdict", file=sys.stderr)
            return 2
    args.include_dir = include_dirs
    args.system_include_dir = system_dirs
    results = []
    for arch in args.arch or [None]:
        results.extend(check(compiler, header, [header], args, arch) for header in headers)
    if any(result == 1 for result in results):
        return 1
    if any(result == 2 for result in results):
        return 2
    return 0


def check(compiler: str, header: str, requested: list[str], args: argparse.Namespace,
          arch: str | None = None) -> int:
    """Read `header`'s closure; every path in `requested` must be in it."""
    system_dirs = [d for d in args.system_include_dir if d]
    # A directory that is also a system directory is searched as one, as CMake
    # emits it: a plain -I for it would change header lookup order.
    system_real = {os.path.realpath(d) for d in system_dirs}
    include_dirs = [d for d in args.include_dir
                    if d and os.path.realpath(d) not in system_real]
    flags = [f for f in args.flag if f]

    header_name = next(
        (relative for root in [*args.include_dir, *system_dirs]
         if root
         if (relative := _relative(header, root)) is not None and relative != "."),
        os.path.basename(header),
    )
    with tempfile.TemporaryDirectory(prefix="ui-free-header-closure-") as temp_dir:
        source = os.path.join(temp_dir, "header_closure.cpp")
        with open(source, "w", encoding="utf-8") as source_file:
            source_file.write(f"#include <{header_name}>\n")
        command = [compiler, "-x", "c++"]
        if not any(f.startswith(("-std=", "/std:")) for f in flags):
            command.append("-std=c++20")
        if getattr(args, "search_args", None) is not None:
            command += args.search_args
        else:
            command += [f"-I{d}" for d in include_dirs]
            command += [f"-isystem{d}" for d in dict.fromkeys(system_dirs)]
        command += [f"-D{d}" for d in args.define if d]
        command += flags
        if arch:
            command += ["-arch", arch]
        command += LEGACY_VIEW_OVERRIDE
        command += ["-E", "-M", "-MT", "x", "-v", source]
        result = subprocess.run(command, capture_output=True, text=True,
                                encoding="utf-8", check=False)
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
    parsed = dependency_rule(result.stdout)
    roots, search_list_complete = _search_roots(result.stderr)
    if parsed is None or parsed[0] != "x":
        print("FAIL: the preprocessor did not report the expected dependency target x; "
              "the output is not a complete closure, so there is no verdict:\n"
              f"{result.stdout}", file=sys.stderr)
        return 2
    deps = parsed[1]
    if not search_list_complete or not roots:
        print(f"FAIL: the preprocessor reported no search list (-v); the dependencies "
              f"cannot be classified, so there is no verdict\n{result.stderr}", file=sys.stderr)
        return 2
    read = {_realpath(d) for d in deps if os.path.isabs(d)}
    # The generated translation unit must be listed too: a report naming only
    # the header was not produced from the source this check preprocessed.
    absent = [h for h in [header, *requested, source] if _realpath(h) not in read]
    if absent:
        print(f"FAIL: the dependency list does not name {', '.join(absent)}; the output is not "
              f"what this check reads, so there is no verdict:\n{result.stdout}", file=sys.stderr)
        return 2
    # -M without -MG lists only files the preprocessor opened. Every entry must
    # name a file that exists: one that does not was never read, so the graph
    # behind it is unknown.
    source_path = os.path.realpath(source)
    unresolved = sorted(d for d in deps
                        if os.path.realpath(d) != source_path and not os.path.isfile(d))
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
