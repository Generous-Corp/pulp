#!/usr/bin/env python3
"""Checks that two trace headers declare the same Perfetto categories in the same order.

    trace_categories_check.py <pulp trace.hpp> <vellum trace.hpp>

A Pulp build whose UI is a Vellum SDK built with tracing compiles Pulp's trace
macros against the Vellum foundation's category registry. Each TRACE_EVENT
compiles in the index of its category in the header it was built with, so the
two lists must hold the same names in the same order: a subset or a reordered
list sends events to the wrong category without any error. Exits 0 when they
match, 1 with the difference when they do not, and 2 when a header cannot be
read or declares no category list.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

BLOCK = re.compile(r"PERFETTO_DEFINE_CATEGORIES\s*\((.*?)\)\s*;", re.DOTALL)
CATEGORY = re.compile(r'perfetto::Category\s*\(\s*"([^"]+)"\s*\)')


class HeaderError(Exception):
    pass


def categories(text: str, where: str) -> list[str]:
    """The category names of the one PERFETTO_DEFINE_CATEGORIES block, in order."""
    blocks = BLOCK.findall(text)
    if len(blocks) != 1:
        raise HeaderError(f"{where} has {len(blocks)} PERFETTO_DEFINE_CATEGORIES blocks, not one")
    names = CATEGORY.findall(blocks[0])
    if not names:
        raise HeaderError(f"{where} declares no perfetto::Category in its block")
    return names


def difference(pulp: list[str], vellum: list[str]) -> list[str]:
    """Lines describing how the lists differ; empty when they are identical."""
    if pulp == vellum:
        return []
    lines = [f"pulp:   {', '.join(pulp)}", f"vellum: {', '.join(vellum)}"]
    for index in range(max(len(pulp), len(vellum))):
        left = pulp[index] if index < len(pulp) else "(none)"
        right = vellum[index] if index < len(vellum) else "(none)"
        if left != right:
            lines.append(f"first difference at index {index}: pulp {left}, vellum {right}")
            break
    return lines


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        return 2
    try:
        lists = []
        for path in map(Path, argv[1:]):
            try:
                text = path.read_text(encoding="utf-8")
            except OSError as error:
                raise HeaderError(f"cannot read {path}: {error}") from error
            lists.append(categories(text, str(path)))
    except HeaderError as error:
        print(f"FAIL {error}", file=sys.stderr)
        return 2
    lines = difference(*lists)
    if lines:
        print("FAIL the trace category lists differ", file=sys.stderr)
        for line in lines:
            print(f"  {line}", file=sys.stderr)
        return 1
    print(f"PASS {len(lists[0])} trace categories match in name and order")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
