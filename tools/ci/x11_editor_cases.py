#!/usr/bin/env python3
"""Run the X11 plug-in editor cases, and fail unless every one ran and passed.

ctest alone cannot promise that: a target that was not built registers no
cases, a skipped or disabled case counts as no failure, and a name filter that
matches only some of them is green. This names each case and reads the JUnit
report for it.

    x11_editor_cases.py run --build-dir BUILD
    x11_editor_cases.py relevant --base REV    # prints true or false
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TEST_SOURCE = "test/test_editor_formats_x11.cpp"
TARGET = "pulp-test-editor-formats-x11"

# Every case of TEST_SOURCE. The selftest fails when the two differ.
CASES = (
    "a scripted CLAP editor follows its host in an X11 window",
    "a scripted VST3 editor follows its host in an X11 window",
)

# What the cases compile, link or are configured by. A path outside this list
# cannot change their result; when in doubt a path belongs here.
RELEVANT = re.compile(
    r"^(core/|integrations/|external/|tools/cmake/|CMakeLists\.txt$|CMakePresets\.json$"
    r"|pulp\.lock$|setup\.sh$|tools/deps/|tools/scripts/bundle_vellum_sdk\.py$"
    r"|test/test_editor_formats_x11\.cpp$|test/support/|test/CMakeLists\.txt$|test/cmake/"
    r"|tools/ci/(x11_editor_cases\.py|governed-build\.sh|linux_build_deps\.json"
    r"|checkout_location_guard\.py|build_dir_lock\.py|install_linux_build_deps\.py)$"
    r"|\.github/actions/install-linux-build-deps/|\.github/workflows/x11-editor-gate\.yml$)"
)


def is_relevant(paths: list[str]) -> bool:
    return any(RELEVANT.match(path) for path in paths)


def missing_cases(registered: set[str]) -> list[str]:
    return [case for case in CASES if case not in registered]


def problems(junit: str) -> list[str]:
    """What keeps the report from showing each case run once and passed."""
    seen: dict[str, list[ET.Element]] = {}
    for case in ET.fromstring(junit).iter("testcase"):
        seen.setdefault(case.get("name", ""), []).append(case)
    found = []
    for name in CASES:
        entries = seen.get(name, [])
        if len(entries) != 1:
            found.append(f"{name}: {len(entries)} results, expected 1")
            continue
        entry = entries[0]
        status = entry.get("status")
        if status != "run" or any(entry.find(tag) is not None for tag in ("failure", "error", "skipped")):
            found.append(f"{name}: did not run and pass (status {status!r})")
    return found


def run(build_dir: Path) -> int:
    listing = subprocess.run(
        ["ctest", "--test-dir", str(build_dir), "-C", "Release", "--show-only=json-v1"],
        capture_output=True, text=True, encoding="utf-8", check=True)
    registered = {test["name"] for test in json.loads(listing.stdout)["tests"]}
    absent = missing_cases(registered)
    if absent:
        print(f"::error title=x11-editor::{TARGET} is not built, or lacks: " + "; ".join(absent))
        return 1
    # A private directory makes the output both fresh and immune to an existing
    # report symlink in the build directory.
    with tempfile.TemporaryDirectory(prefix="x11-editor-", dir=build_dir.resolve()) as tmp:
        report = Path(tmp) / "report.xml"
        select = "|".join(f"^{re.escape(case)}$" for case in CASES)
        ctest = subprocess.run(
            ["ctest", "--test-dir", str(build_dir), "-C", "Release", "--output-on-failure",
             "--no-tests=error", "-R", select, "--output-junit", str(report)], check=False)
        bad = problems(report.read_text(encoding="utf-8")) if report.is_file() else ["ctest wrote no report"]
    if ctest.returncode != 0:
        bad.append(f"ctest exited {ctest.returncode}")
    for line in bad:
        print(f"::error title=x11-editor::{line}")
    if not bad:
        print(f"all {len(CASES)} X11 editor cases ran and passed")
    return 1 if bad else 0


def changed_paths(base: str) -> list[str]:
    diff = subprocess.run(["git", "diff", "--name-only", "--no-renames", "-z", f"{base}...HEAD"], cwd=REPO,
                          capture_output=True, check=True)
    return [os.fsdecode(path) for path in diff.stdout.split(b"\0") if path]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("run").add_argument("--build-dir", type=Path, required=True)
    commands.add_parser("relevant").add_argument("--base", required=True)
    args = parser.parse_args(argv)
    if args.command == "run":
        return run(args.build_dir)
    print("true" if is_relevant(changed_paths(args.base)) else "false")
    return 0


if __name__ == "__main__":
    sys.exit(main())
