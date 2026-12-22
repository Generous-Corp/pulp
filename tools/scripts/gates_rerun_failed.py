#!/usr/bin/env python3
"""Validate a gates summary and rerun only timeout CTest failures."""
from __future__ import annotations
import argparse, json, os, re, subprocess, sys
from pathlib import Path

def refuse(message: str) -> int:
    print(f"gates: rerun refused: {message}", file=sys.stderr)
    return 2

def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("summary", type=Path)
    parser.add_argument("--repo-root", type=Path, required=True)
    args = parser.parse_args()
    try:
        summary = json.loads(args.summary.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return refuse(f"cannot read summary: {exc}")
    head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=args.repo_root, check=False,
                          capture_output=True, encoding="utf-8").stdout.strip()
    if summary.get("head") != head:
        return refuse(f"summary head {summary.get('head', '<missing>')} differs from HEAD {head}")
    failed_gates = summary.get("failed_gates")
    if not isinstance(failed_gates, list) or not failed_gates or not all(
        isinstance(gate, str) and gate for gate in failed_gates
    ):
        return refuse("summary has no valid failed_gates")
    recording_errors = summary.get("ctest_failure_recording_errors", [])
    if not isinstance(recording_errors, list) or any(
        not isinstance(error, str) or not error for error in recording_errors
    ):
        return refuse("summary has invalid CTest failure recording errors")
    if recording_errors:
        return refuse("; ".join(recording_errors))
    failures = summary.get("ctest_failures")
    if not isinstance(failures, list) or not failures:
        return refuse("summary has no failed CTest tests")
    names: list[str] = []
    failures_by_suite: dict[str, list[dict]] = {}
    for failure in failures:
        if not isinstance(failure, dict) or failure.get("status") != "timeout":
            return refuse("summary contains a non-timeout failure")
        suite = failure.get("suite")
        if not isinstance(suite, str) or not suite:
            return refuse("summary contains a CTest failure without a suite")
        name = failure.get("name")
        if not isinstance(name, str) or not name or "\n" in name:
            return refuse("summary contains an invalid CTest name")
        failures_by_suite.setdefault(suite, []).append(failure)
        if name not in names:
            names.append(name)
    if set(failures_by_suite) != set(failed_gates):
        return refuse("every failed gate must be a CTest suite with recorded timeout failures")
    build_dir = Path(os.environ["PULP_GATES_BUILD_DIR"]) if os.environ.get("PULP_GATES_BUILD_DIR") else None
    if build_dir is None:
        candidates = sorted(args.repo_root.glob("build*/"), key=lambda p: p.stat().st_mtime, reverse=True)
        build_dir = candidates[0] if candidates else None
    if build_dir is None or not build_dir.is_dir():
        return refuse("no configured build directory; set PULP_GATES_BUILD_DIR")
    pattern = "^(" + "|".join(re.escape(name) for name in names) + ")$"
    command = ["ctest", "--test-dir", str(build_dir), "-R", pattern,
               "--output-on-failure", "--no-tests=error"]
    print("▸ rerunning timed-out checks: " + ", ".join(names), file=sys.stderr)
    result = subprocess.run(command, cwd=args.repo_root, check=False)
    if result.returncode == 0:
        print(f"gates: ✓ re-ran {', '.join(names)}; the rest passed in the earlier run at {head}.", file=sys.stderr)
    return result.returncode

if __name__ == "__main__":
    raise SystemExit(main())
