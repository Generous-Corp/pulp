#!/usr/bin/env python3
"""Enforce the pulp-format-core / pulp-format-view header boundary.

pulp-format-core is exactly what compiles and links without the view layer.
That rule only holds if no header a core consumer can reach drags pulp/view in,
so this walks the transitive include closure of every header under
core/format/include and classifies it.

This gate covers HEADERS only, and that scope is deliberate but not the whole
rule. pulp-format-core links without the view layer, and every core-classified
header is view-free -- but one core SOURCE, format.cpp, does include
pulp/view/view.hpp, because libstdc++ needs view::View complete to instantiate
~unique_ptr<View> in Processor::create_view()'s return path. That include adds
no view symbol to the archive, so the link property this split exists for is
unaffected; the core-only link proof (pulp-test-format-core-only-consumer) is
what enforces it.

A header is view-coupled if its closure touches pulp/view, pulp/canvas or
pulp/render. Those headers are listed in VIEW_HEADERS below; every other header
must stay view-free. A header that starts reaching view without being added to
the list fails this check, which is the signal that either the include is
unintended or the target boundary has moved.

The walk deliberately ignores preprocessor conditionals: it follows every
#include regardless of #if. That over-approximates (a header whose view include
sits under an #if is classified as view-coupled even in a configuration that
leaves it out), which is the safe direction, because it can only classify a
header as more coupled than it is, never less.

Exit codes: 0 clean, 1 boundary violated, 2 the walker could not resolve part of
the include graph and its verdicts cannot be trusted.
"""

from __future__ import annotations

import argparse
import os
import re
import sys

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[">]')
VIEW_PREFIXES = ("pulp/view/", "pulp/canvas/", "pulp/render/")
FORBIDDEN_PREFIXES = ("vellum/",)

# Some public headers are generated during the build.  The source template is
# the authoritative include graph for this static check; generated output is
# not present in a source checkout and must not make the boundary gate
# inconclusive.
GENERATED_TEMPLATES = {
    "pulp/runtime/build_info.hpp": "core/runtime/include/pulp/runtime/build_info.hpp.in",
}

# Headers whose include closure legitimately reaches the view layer. These are
# the pulp-format-view surface. Keep sorted.
VIEW_HEADERS = {
    "pulp/format/app_updates_bridge.hpp",
    "pulp/format/app_updates_settings_view.hpp",
    "pulp/format/detail/au_v2_editor_resize.hpp",
    "pulp/format/detail/standalone_editor_chrome.hpp",
    "pulp/format/detail/standalone_musical_typing.hpp",
    "pulp/format/detail/standalone_updater_menu.hpp",
    "pulp/format/detail/standalone_window_factory.hpp",
    "pulp/format/editor_idle_pump.hpp",
    "pulp/format/editor_ui.hpp",
    "pulp/format/gpu_host_select.hpp",
    "pulp/format/panic_target.hpp",
    "pulp/format/reload/reloadable_shell.hpp",
    "pulp/format/reload/scripted_ui_swap_unit.hpp",
    "pulp/format/settings_panel.hpp",
    "pulp/format/standalone_settings.hpp",
    "pulp/format/view_bridge.hpp",
    "pulp/format/vst3_plug_view.hpp",
}

# The authoring headers pulp::dsl and pulp::sequence consume. If any of these
# ever becomes view-coupled the split has failed at its stated purpose, so they
# are named rather than left to the general rule.
AUTHORING_HEADERS = {
    "pulp/format/processor.hpp",
    "pulp/format/process_context.hpp",
    "pulp/format/graph_runtime_executor.hpp",
}


def include_dirs(repo: str, core: str | None = None) -> list[str]:
    """Every <core>/<subsystem>/include directory; <core> is <repo>/core
    unless named (the ctest names it, so its declared inputs cover the whole
    closure the walk may read)."""
    core = core or os.path.join(repo, "core")
    dirs = []
    for entry in sorted(os.listdir(core)):
        candidate = os.path.join(core, entry, "include")
        if os.path.isdir(candidate):
            dirs.append(candidate)
    return dirs


LEGACY_COND_RE = re.compile(
    r"^\s*#\s*(?P<kw>if|elif)\s+(?P<neg>!?)\s*PULP_FORMAT_LEGACY_VIEW\s*(?://.*|/\*.*)?$")
COND_OPEN_RE = re.compile(r"^\s*#\s*(if|ifdef|ifndef)\b")
COND_ELIF_RE = re.compile(r"^\s*#\s*elif\b")
COND_ELSE_RE = re.compile(r"^\s*#\s*else\b")
COND_END_RE = re.compile(r"^\s*#\s*endif\b")


class WalkError(Exception):
    """The walker could not read a file it had to read; no verdict holds."""


def live_lines(lines: list[str], legacy_view_off: bool) -> list[str]:
    """The lines a walk follows.

    Without legacy_view_off every branch of every conditional is followed.
    With it, a branch a compile with PULP_FORMAT_LEGACY_VIEW=0 provably skips
    is dropped and every other branch is kept: `PULP_FORMAT_LEGACY_VIEW` is
    false and `!PULP_FORMAT_LEGACY_VIEW` true, and any other condition may be
    either. Each conditional tracks whether an earlier branch was DEFINITELY
    taken; a later #elif or #else is feasible unless one was, so an unknown
    #elif never hides the #else after it."""
    if not legacy_view_off:
        return lines
    # Per open conditional: [active branch feasible, an earlier branch definitely taken].
    stack: list[list[bool]] = []
    out = []

    def open_branch(cond: re.Match | None) -> list[bool]:
        if cond is None:
            return [True, False]  # unknown condition: feasible, not certain
        if cond.group("neg") == "!":
            return [True, True]  # !PULP_FORMAT_LEGACY_VIEW: certainly taken
        return [False, False]  # PULP_FORMAT_LEGACY_VIEW: certainly not taken

    for line in lines:
        cond = LEGACY_COND_RE.match(line)
        if cond and cond.group("kw") == "if":
            stack.append(open_branch(cond))
            continue
        if COND_OPEN_RE.match(line):
            stack.append(open_branch(None))
            continue
        if COND_ELIF_RE.match(line):
            if stack:
                taken_before = stack[-1][1]
                feasible, certain = open_branch(cond)
                stack[-1] = [feasible and not taken_before, taken_before or certain]
            continue
        if COND_ELSE_RE.match(line):
            if stack:
                stack[-1] = [not stack[-1][1], True]
            continue
        if COND_END_RE.match(line):
            if stack:
                stack.pop()
            continue
        if all(feasible for feasible, _certain in stack):
            out.append(line)
    return out


def build_walker(dirs: list[str], repo: str, legacy_view_off: bool = False):
    cache: dict[str, tuple[frozenset, frozenset, frozenset]] = {}

    def resolve(name: str) -> str | None:
        for d in dirs:
            path = os.path.join(d, name)
            if os.path.isfile(path):
                return path
        template = GENERATED_TEMPLATES.get(name)
        if template:
            path = os.path.join(repo, template)
            if os.path.isfile(path):
                return path
        return None

    def walk(path: str, stack: frozenset = frozenset()) -> tuple[frozenset, frozenset]:
        if path in cache:
            return cache[path]
        if path in stack:
            return frozenset(), frozenset(), frozenset()
        views: set[str] = set()
        unresolved: set[str] = set()
        forbidden: set[str] = set()
        try:
            with open(path, encoding="utf-8", errors="replace") as handle:
                lines = handle.read().splitlines()
        except OSError as error:
            raise WalkError(f"cannot read {path}: {error.strerror or error}") from error
        for line in live_lines(lines, legacy_view_off):
            match = INCLUDE_RE.match(line)
            if not match:
                continue
            name = match.group(1)
            if name.startswith(FORBIDDEN_PREFIXES):
                forbidden.add(name)
                continue
            if not name.startswith("pulp/"):
                continue
            if name.startswith(VIEW_PREFIXES):
                views.add(name)
                continue
            if name.startswith(FORBIDDEN_PREFIXES):
                forbidden.add(name)
                continue
            target = resolve(name)
            if target is None:
                unresolved.add(name)
                continue
            sub_views, sub_unresolved, sub_forbidden = walk(target, stack | {path})
            views |= sub_views
            unresolved |= sub_unresolved
            forbidden |= sub_forbidden
        result = (frozenset(views), frozenset(unresolved), frozenset(forbidden))
        cache[path] = result
        return result

    return walk


def check_ui_free(repo: str, headers: list[str], core: str | None = None) -> int:
    """A view-coupled header that must still be view-free with the macro 0
    (an SDK whose UI comes from Vellum compiles it that way)."""
    fmt_include = os.path.join(repo, "core", "format", "include")
    walk = build_walker(include_dirs(repo, core), repo, legacy_view_off=True)
    status = 0
    for rel in headers:
        path = os.path.join(fmt_include, rel)
        if not os.path.isfile(path):
            print(f"FAIL: {rel} is not a header under core/format/include ({path})",
                  file=sys.stderr)
            return 2
        try:
            views, unresolved, forbidden = walk(path)
        except WalkError as error:
            print(f"FAIL: {rel}: {error}; the verdict cannot be trusted", file=sys.stderr)
            return 2
        if unresolved:
            print(f"FAIL: {rel}: unresolved includes {sorted(unresolved)}; the verdict "
                  "cannot be trusted", file=sys.stderr)
            return 2
        reached = sorted(views | forbidden)
        if reached:
            print(f"FAIL: {rel} reaches {', '.join(reached)} with "
                  "PULP_FORMAT_LEGACY_VIEW=0", file=sys.stderr)
            status = 1
        else:
            print(f"ok: {rel} reaches no UI header with PULP_FORMAT_LEGACY_VIEW=0")
    return status


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", required=True, help="repository root")
    parser.add_argument(
        "--print-view-headers", action="store_true",
        help="print the declared view-coupled headers (one per line, relative "
             "to core/format/include) and exit; the build reads this list to "
             "compile every other format header at PULP_FORMAT_LEGACY_VIEW=0")
    parser.add_argument(
        "--ui-free", metavar="HEADER", action="append", default=[],
        help="walk HEADER (relative to core/format/include) as a compile with "
             "PULP_FORMAT_LEGACY_VIEW=0 sees it and fail when its closure "
             "reaches pulp/view, pulp/canvas, pulp/render or vellum; repeatable")
    parser.add_argument(
        "--core", metavar="DIR",
        help="the directory whose <subsystem>/include directories the walk "
             "searches (default: <repo>/core)")
    args = parser.parse_args()
    if args.ui_free:
        return check_ui_free(os.path.abspath(args.repo), args.ui_free,
                             os.path.abspath(args.core) if args.core else None)
    if args.print_view_headers:
        for rel in sorted(VIEW_HEADERS):
            print(rel)
        return 0

    repo = os.path.abspath(args.repo)
    fmt_include = os.path.join(repo, "core", "format", "include")
    if not os.path.isdir(fmt_include):
        print(f"FAIL: {fmt_include} is not a directory", file=sys.stderr)
        return 2

    dirs = include_dirs(repo)
    walk = build_walker(dirs, repo)

    headers = []
    for dirpath, _dirnames, filenames in os.walk(fmt_include):
        for filename in filenames:
            if filename.endswith((".hpp", ".h")):
                headers.append(os.path.join(dirpath, filename))
    headers.sort()

    if not headers:
        print("FAIL: no format headers found; the walker is misconfigured",
              file=sys.stderr)
        return 2

    reaching: dict[str, list[str]] = {}
    unresolved_any: dict[str, list[str]] = {}
    forbidden_any: dict[str, list[str]] = {}
    for path in headers:
        rel = os.path.relpath(path, fmt_include)
        try:
            views, unresolved, forbidden = walk(path)
        except WalkError as error:
            print(f"INCONCLUSIVE: {rel}: {error}", file=sys.stderr)
            return 2
        if views:
            reaching[rel] = sorted(views)
        if unresolved:
            unresolved_any[rel] = sorted(unresolved)
        if forbidden:
            forbidden_any[rel] = sorted(forbidden)

    # An unresolved pulp/* include means the walker could not see part of the
    # graph, so a "view-free" verdict below would be an artefact of not looking.
    # Refuse to report either way.
    if unresolved_any:
        print("INCONCLUSIVE: unresolved pulp/* includes; verdicts are not "
              "trustworthy", file=sys.stderr)
        for rel, names in sorted(unresolved_any.items()):
            print(f"  {rel}: {', '.join(names)}", file=sys.stderr)
        return 2

    # Control: the walker must be able to SEE view coupling. If nothing at all
    # reaches view, the resolver is broken rather than the tree being clean.
    if not reaching:
        print("INCONCLUSIVE: no format header reaches pulp/view at all, which "
              "means the include resolver is not working -- view_bridge.hpp "
              "alone should always reach it", file=sys.stderr)
        return 2

    failures = []

    for rel, names in sorted(forbidden_any.items()):
        failures.append(
            f"{rel} reaches forbidden Vellum headers: {', '.join(names)}")

    unexpected = sorted(set(reaching) - VIEW_HEADERS)
    for rel in unexpected:
        failures.append(
            f"{rel} reaches the view layer but is classified to "
            f"pulp-format-core (via {', '.join(reaching[rel])})")

    stale = sorted(VIEW_HEADERS - set(reaching))
    for rel in stale:
        failures.append(
            f"{rel} is listed as view-coupled but no longer reaches the view "
            f"layer; move it to pulp-format-core and drop it from the list")

    for rel in sorted(AUTHORING_HEADERS):
        if rel in reaching:
            failures.append(
                f"{rel} is an authoring header consumed by pulp::dsl and "
                f"pulp::sequence and must never reach the view layer "
                f"(via {', '.join(reaching[rel])})")

    if failures:
        print("FAIL: pulp-format header boundary violated", file=sys.stderr)
        for failure in failures:
            print(f"  {failure}", file=sys.stderr)
        return 1

    print(f"OK: {len(headers)} format headers checked, "
          f"{len(reaching)} view-coupled as declared, "
          f"{len(headers) - len(reaching)} view-free")
    return 0


if __name__ == "__main__":
    sys.exit(main())
