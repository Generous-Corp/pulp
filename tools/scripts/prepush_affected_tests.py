#!/usr/bin/env python3
"""Run the tests affected by the current head before a local push."""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))

import affected_targets
import changed_surface_inventory as inventory
import pr_head_affected_tests as runner
import source_selftests as selftests

UNBUILT = 2
NO_CONFIGURED_BUILD = 77
NEEDS_COMPILED_TARGETS = 78
# run_budgeted's result lists other than "passed", and what each one means here.
NOT_PASSED = (("failed", "FAILED"), ("skipped", "NOT RUN (time budget)"), ("notrun", "SKIPPED BY THE TEST"),
              ("excluded_or_absent", "NOT IN THE CTEST REPORT"), ("unbuilt", "UNBUILT PREREQUISITE"))


def find_build(root: Path, requested: str | None) -> Path | None:
    env = os.environ if requested is None else {selftests.GATES_BUILD_DIR_ENV: requested}
    return selftests.choose_build_dir(root, env)[0]


def build_affected_targets(root: Path, build: Path, targets: list[str]) -> int:
    if not targets:
        return 0
    pulp = os.environ.get("PULP_CLI", "pulp")
    command = [pulp, "build"]
    for target in targets:
        command.extend(("--target", target))
    try:
        built = subprocess.run(command, cwd=root, check=False,
                               env={**os.environ, "PULP_BUILD_DIR": str(build)})
    except OSError as exc:
        print(f"prepush-affected-tests: UNBUILT: cannot run {pulp}: {exc}", file=sys.stderr)
        return UNBUILT
    if built.returncode != 0:
        print(
            "prepush-affected-tests: UNBUILT: pulp build could not materialize "
            f"{len(targets)} affected target(s) (exit {built.returncode}).",
            file=sys.stderr,
        )
        return UNBUILT
    return 0


def run_tests(build: Path, tests: list[str], budget: float, jobs: int) -> int:
    if not tests:
        return 0
    # Kept after the run: it holds the output of every test, also when the caller shows only the last lines.
    junit = build / "prepush-affected-junit"
    junit.mkdir(exist_ok=True)
    for old in junit.glob("batch-*"):
        old.unlink()
    results = runner.run_budgeted(build, tests, budget, jobs, "", junit, chunk=max(8 * jobs, 16))
    missing = sorted(set(tests) - set(results["passed"]))
    reasons = {test: reason for key, reason in NOT_PASSED for test in results.get(key, ())}
    for test in missing:
        print(f"prepush-affected-tests: {reasons.get(test, 'NO RESULT')}: {test}", file=sys.stderr)
    if missing:
        print(f"prepush-affected-tests: {len(missing)} of {len(tests)} test(s) did not pass; "
              f"CTest reports: {junit}", file=sys.stderr)
    return int(bool(missing))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--base", default="origin/main")
    parser.add_argument("--build-dir")
    parser.add_argument("--budget-secs", type=float, default=600.0)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args(argv)
    if os.environ.get("PULP_TARTCI_LEASE_HELD") == "1":
        args.jobs = min(args.jobs, int(os.environ["PULP_BUILD_JOBS"]))
    root = args.root.resolve()
    build = find_build(root, args.build_dir)
    if build is None:
        print("prepush-affected-tests: NOT CHECKED: no configured build tree; "
              "run tools/scripts/gates.sh --bootstrap origin/main", file=sys.stderr)
        return NO_CONFIGURED_BUILD
    try:
        families = affected_targets.policy_families(root)
        selection = inventory.project_working_diff(build, root, args.base, threshold=1.0,
                                                   families=families)
        local_build = root / "build"
        if (args.build_dir is None and not os.environ.get(selftests.GATES_BUILD_DIR_ENV)
                and build != local_build and selection.tests != selection.source_tests
                and (local_build / "build.ninja").is_file()
                and not selftests.unusable_build_reason(local_build, root)):
            build = local_build
            selection = inventory.project_working_diff(build, root, args.base, threshold=1.0,
                                                       families=families)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"prepush-affected-tests: cannot read the test plan: {error}", file=sys.stderr)
        return UNBUILT
    targets = selection.targets
    sources = selection.target_sources or (["artifact"] if targets or selection.tests else [])
    print(
        f"prepush-affected-tests: plan={len(targets)} targets/{len(selection.tests)} "
        f"tests source={','.join(sorted(sources)) or 'none'}",
        file=sys.stderr,
    )
    if selection.mode == "all":
        command = [
            sys.executable, str(root / "tools/ci/pr_head_affected_tests.py"),
            "--build-dir", str(build), "--base", args.base, "--head", "HEAD",
            "--budget-secs", str(args.budget_secs), "--jobs", str(args.jobs),
            # Defer tests whose declared targets are missing from the gate build.
            "--unbuilt-not-checked",
        ]
        return subprocess.run(command, cwd=root, check=False).returncode
    if build == local_build and (build / "build.ninja").is_file():
        build_rc = build_affected_targets(root, build, targets)
        if build_rc:
            return build_rc
        tests = selection.tests
        if targets:
            # Catch2 cases may only appear in the inventory after the build.
            try:
                refreshed = inventory.project_working_diff(
                    build, root, args.base, threshold=1.0, families=families)
            except (OSError, ValueError, subprocess.CalledProcessError) as error:
                print(f"prepush-affected-tests: cannot refresh the test plan: {error}",
                      file=sys.stderr)
                return UNBUILT
            tests = sorted(set(tests) | set(refreshed.tests))
        return run_tests(build, tests, args.budget_secs, args.jobs)

    deferred = sorted(set(selection.tests) - set(selection.source_tests))
    result = run_tests(build, selection.source_tests, args.budget_secs, args.jobs)
    if deferred:
        print(
            f"prepush-affected-tests: NEEDS_COMPILED_TARGETS ({NEEDS_COMPILED_TARGETS}): "
            f"tests: {', '.join(deferred)}; targets: {', '.join(targets) or 'unknown'}",
            file=sys.stderr,
        )
        return NEEDS_COMPILED_TARGETS
    return result


if __name__ == "__main__":
    raise SystemExit(main())
