#!/usr/bin/env python3
"""Checks that an image traces through another image's Perfetto and carries none of its own.

    check_perfetto_consumer.py <image>...

A Pulp build whose UI is a Vellum SDK built with tracing compiles Pulp's trace
macros against the Vellum foundation library's Perfetto runtime
(integrations/pulp-vellum/cmake/PulpVellumTracing.cmake). A second
Perfetto linked into a Pulp image would give it a runtime of its own: its
events would go to a muxer nobody initialized, and the process would hold two
registries. For each image this requires that it defines none of the state one
Perfetto runtime owns (the muxer, the track-event category registry and its
per-category enable flags), hidden or exported, and that it references the
category registry, so it is an image that traces at all. Template code the
image instantiates names the registry as an argument and is its own; it does
not count. Exits 0 when every image passes, 1 when one fails, and 2 when nm
cannot read one.
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

CATEGORY_REGISTRY = "__ZN8perfetto20perfetto_track_event8internal17kCategoryRegistryE"
RUNTIME_OWNED = re.compile(
    r"^__Z(?:TV)?N8perfetto8internal(?:12TracingMuxer|16TracingMuxerImpl)"
    r"|^__ZN8perfetto20perfetto_track_event8internal"
    r"(?:17kCategoryRegistry|24g_category_state_storage)E$")


class InspectionError(Exception):
    """nm could not read an image; that is a failure, never an empty list."""


def run_nm(flag: str, image: Path) -> list[str]:
    if not image.is_file():
        raise InspectionError(f"{image} does not exist")
    result = subprocess.run(["nm", flag, str(image)], capture_output=True, text=True,
                            encoding="utf-8", errors="replace")
    if result.returncode != 0:
        raise InspectionError(f"nm {flag} {image} failed ({result.returncode}): {result.stderr.strip()}")
    return result.stdout.splitlines()


def defined_symbols(image: Path) -> list[str]:
    """Every symbol the image defines, local and private ones included (nm -U)."""
    symbols = []
    for line in run_nm("-U", image):
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[1] not in ("U", "-"):
            symbols.append(parts[2])
    return symbols


def undefined_symbols(image: Path) -> list[str]:
    return [line.split()[-1] for line in run_nm("-u", image) if line.strip()]


def image_errors(image: Path) -> list[str]:
    defined = defined_symbols(image)
    undefined = undefined_symbols(image)
    errors = []
    owned = sorted({symbol for symbol in defined if RUNTIME_OWNED.search(symbol)})
    if owned:
        shown = ", ".join(owned[:4]) + (f" and {len(owned) - 4} more" if len(owned) > 4 else "")
        errors.append(f"{image.name} defines Perfetto runtime state itself ({shown}); "
                      "it must resolve it from the Vellum foundation library")
    if CATEGORY_REGISTRY not in undefined:
        errors.append(f"{image.name} does not reference the track-event category registry, "
                      "so it does not trace through another image")
    return errors


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        return 2
    failures = 0
    for image in map(Path, argv[1:]):
        try:
            errors = image_errors(image)
        except InspectionError as error:
            print(f"FAIL {error}", file=sys.stderr)
            return 2
        for error in errors:
            print(f"FAIL {error}", file=sys.stderr)
        failures += bool(errors)
        if not errors:
            print(f"PASS {image.name} traces through another image's Perfetto")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
