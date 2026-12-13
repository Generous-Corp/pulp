#!/usr/bin/env python3
"""Every module listed in docs/status/modules.yaml has a source directory.

An entry names its directory with an optional `path:` field, relative to the
repository root (for example `integrations/pulp-native`); without one the
directory is `core/<name>`. A path must stay inside the repository and under
`core/` or `integrations/`, the two places Pulp keeps modules.

It also keeps both module manifests editable by many branches at once: no line
of docs/status/modules.yaml or docs/reference/modules.md may exceed
that file's ceiling in LINE_CEILINGS (a markdown table row, which cannot be
wrapped, gets MAX_TABLE_ROW). A paragraph or summary that runs on as one line
makes every branch that adds a component to it conflict with every other, so
list one component per line: sentence-per-line paragraphs, a `components:` list
in YAML.

Exit 0 when every check passes, 1 with one line per problem otherwise.
Usage: modules_yaml_dirs_check.py [--root ROOT] [--modules FILE] [--reference FILE]
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path, PurePosixPath

ALLOWED_PREFIXES = ("core", "integrations")
# Per-file ceiling for a non-table line.
LINE_CEILINGS = {
    "docs/status/modules.yaml": 400,
    "docs/reference/modules.md": 400,
}
MAX_TABLE_ROW = 1100
_NAME = re.compile(r"^\s*-\s+name:\s*(\S.*?)\s*$")
_PATH = re.compile(r"^\s+path:\s*(\S.*?)\s*$")


def read_entries(text: str) -> list[tuple[str, str | None]]:
    """(name, path or None) for each `- name:` entry, in order."""
    entries: list[tuple[str, str | None]] = []
    for line in text.splitlines():
        if match := _NAME.match(line):
            entries.append((match.group(1), None))
        elif (match := _PATH.match(line)) and entries:
            name, _ = entries[-1]
            entries[-1] = (name, match.group(1))
    return entries


def problems(root: Path, entries: list[tuple[str, str | None]]) -> list[str]:
    found: list[str] = []
    for name, path in entries:
        if path is None:
            directory = PurePosixPath("core", name)
        else:
            directory = PurePosixPath(path)
            if directory.is_absolute() or ".." in directory.parts or not directory.parts:
                found.append(f"modules.yaml lists '{name}' with path '{path}', which leaves the repository")
                continue
            if directory.parts[0] not in ALLOWED_PREFIXES:
                found.append(
                    f"modules.yaml lists '{name}' with path '{path}', which is not under core/ or integrations/"
                )
                continue
        if not (root / directory).is_dir():
            found.append(f"modules.yaml lists '{name}' but {directory}/ does not exist")
    return found


_FENCE = re.compile(r"^(`{3,}|~{3,})(.*)$")
_DELIMITER = re.compile(r"^\|(\s*:?-+:?\s*\|)+$")


def _is_piped(stripped: str) -> bool:
    return len(stripped) > 1 and stripped.startswith("|") and stripped.endswith("|")


def _table_rows(lines: list[str]) -> set[int]:
    """1-based numbers of real table rows: a pipe-bounded header line directly
    followed by a delimiter row (`|---|---|`) with the same column count, and
    the pipe-bounded lines after them, all outside a code fence."""
    rows: set[int] = set()
    fence = ""
    in_table = False
    for number, line in enumerate(lines, start=1):
        stripped = line.strip()
        opener = _FENCE.match(stripped)
        if fence:
            # A closing fence is only the same character, at least as long, with nothing after it.
            if opener and opener.group(1)[0] == fence[0] and len(opener.group(1)) >= len(fence) and not opener.group(2).strip():
                fence = ""
            in_table = False
            continue
        if opener:
            fence = opener.group(1)
            in_table = False
            continue
        if not _is_piped(stripped):
            in_table = False
            continue
        if in_table:
            rows.add(number)
        elif number > 1 and _DELIMITER.match(stripped):
            header = lines[number - 2].strip()
            if _is_piped(header) and header.count("|") == stripped.count("|") and (number - 1) not in rows:
                rows.update((number - 1, number))
                in_table = True
    return rows


def long_lines(path: Path, label: str, ceiling: int | None = None) -> list[str]:
    """One problem per line over its limit; table rows get MAX_TABLE_ROW."""
    ceiling = LINE_CEILINGS[label] if ceiling is None else ceiling
    found: list[str] = []
    lines = path.read_text(encoding="utf-8").splitlines()
    table = _table_rows(lines)
    for number, line in enumerate(lines, start=1):
        limit = MAX_TABLE_ROW if number in table else ceiling
        if len(line) > limit:
            found.append(
                f"{label}:{number} is {len(line)} characters, over the {limit} limit; "
                "put one component per line"
            )
    return found


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--modules", type=Path)
    parser.add_argument("--reference", type=Path)
    args = parser.parse_args(argv)
    modules = args.modules or args.root / "docs" / "status" / "modules.yaml"
    entries = read_entries(modules.read_text(encoding="utf-8"))
    if not entries:
        print(f"modules-yaml-dirs: no '- name:' entries in {modules}", file=sys.stderr)
        return 1
    found = problems(args.root, entries)
    found += long_lines(modules, "docs/status/modules.yaml")
    reference = args.reference or args.root / "docs" / "reference" / "modules.md"
    if reference.is_file():
        found += long_lines(reference, "docs/reference/modules.md")
    else:
        found.append(f"docs/reference/modules.md: expected manifest {reference} is missing")
    for line in found:
        print(line)
    if not found:
        print(f"modules-yaml-dirs: OK, {len(entries)} module directories exist, no overlong lines")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
