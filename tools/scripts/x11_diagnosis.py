#!/usr/bin/env python3
"""Repeat the registered Linux GLX and popup keyboard tests under CTest."""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import xml.etree.ElementTree as ET
from pathlib import Path

GLX_BINARY = "pulp-test-native-gl-surface-x11"
POPUP_BINARY = "pulp-test-plugin-view-host-factory"
MAPPING = "mapping and unmapping updates the on-screen state"
POPUP = "X11 popup keyboard navigation restores DAW focus and forwards transport"
ATTEMPTS = 10


def select_tests(tests: list[dict]) -> list[str]:
    selected = []
    for test in tests:
        command = [Path(arg).name for arg in test.get("command", [])]
        name = test["name"]
        if GLX_BINARY not in command and not (name == POPUP and POPUP_BINARY in command):
            continue
        if command[0] != "xvfb-run":
            raise ValueError(f"{name} is missing its Xvfb wrapper")
        selected.append(name)
    if not {MAPPING, POPUP}.issubset(selected) or len(selected) != len(set(selected)):
        raise ValueError(f"Missing required X11 tests or ambiguous registration: {selected}")
    return sorted(selected)


def read_attempt(report: Path, names: list[str]) -> dict[str, str]:
    results = {}
    for case in ET.parse(report).iter("testcase"):
        name = case.attrib["name"]
        if name in results:
            raise ValueError(f"{report}: multiple results for {name}")
        status = case.get("status")
        if status == "run" and case.find("failure") is None and case.find("skipped") is None:
            results[name] = "pass"
        elif status == "fail" and case.find("failure") is not None:
            results[name] = "fail"
        else:
            results[name] = "not run"
    if results.keys() != set(names):
        raise ValueError(f"{report}: expected {names}, got {list(results)}")
    return results


def run(build: Path, output: Path, side: str, revision: str) -> int:
    output.mkdir(parents=True, exist_ok=True)
    ctest = ["ctest", "--test-dir", str(build), "-C", "Release"]
    discovery = subprocess.check_output(ctest + ["--show-only=json-v1"], text=True, encoding="utf-8")
    names = select_tests(json.loads(discovery)["tests"])
    # CTest uses CMake regular expressions. Escape metacharacters in test names.
    escaped = [re.sub(r"([.\\^$*+?()\[\]|])", r"\\\1", name) for name in names]
    pattern = "^(" + "|".join(escaped) + ")$"
    totals = {name: {"pass": 0, "fail": 0, "not run": 0} for name in names}
    for attempt in range(1, ATTEMPTS + 1):
        print(f"{side} {revision}: X11 attempt {attempt}/{ATTEMPTS}", flush=True)
        report = output / f"attempt-{attempt:02d}.xml"
        completed = subprocess.run(
            ctest + ["-R", pattern, "-j", "1", "--no-tests=error",
                     "--output-on-failure", "--output-junit", str(report.resolve())],
            check=False,
        )
        # CTest returns 8 when any selected case fails.
        if completed.returncode != 8:
            completed.check_returncode()
        for name, result in read_attempt(report, names).items():
            totals[name][result] += 1

    lines = [f"### X11 diagnosis {side} at `{revision}`", "",
             "| Test | Passed | Failed | Not run |", "| --- | ---: | ---: | ---: |"]
    for name, counts in totals.items():
        lines.append(f"| {name} | {counts['pass']}/{ATTEMPTS} | {counts['fail']} | {counts['not run']} |")
    summary = "\n".join(lines) + "\n"
    print(summary, end="")
    (output / "summary.md").write_text(summary, encoding="utf-8")
    if summary_path := os.environ.get("GITHUB_STEP_SUMMARY"):
        with Path(summary_path).open("a", encoding="utf-8") as stream:
            stream.write(summary)
    return int(any(counts["not run"] for counts in totals.values()))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--side", choices=["A", "B"], required=True)
    parser.add_argument("--revision", required=True)
    args = parser.parse_args()
    return run(args.build, args.output, args.side, args.revision)


if __name__ == "__main__":
    raise SystemExit(main())
