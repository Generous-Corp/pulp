#!/usr/bin/env python3
"""Run the tests affected by the current head before a local push."""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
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


def find_build(root: Path, requested: str | None) -> Path | None:
    env = os.environ if requested is None else {selftests.GATES_BUILD_DIR_ENV: requested}
    return selftests.choose_build_dir(root, env)[0]


def build_affected_targets(root: Path, build: Path, targets: list[str]) -> int:
    if not targets:
        return 0
    if build != root / "build":
        print(
            f"prepush-affected-tests: NOT CHECKED: needs {len(targets)} compiled target(s): "
            f"{', '.join(targets)}; build on a build host or push from one",
            file=sys.stderr,
        )
        return NEEDS_COMPILED_TARGETS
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


def workflow_script_tests(root: Path, paths: list[str]) -> list[dict]:
    """Use the workflow's direct test entry for each changed Python script."""
    scripts = [Path(path) for path in paths if path.endswith(".py")]
    if not scripts or any(not (path.endswith(".py") or runner.is_non_test_path(path))
                          for path in paths):
        return []
    tests = {
        script if script.name.startswith("test_") else script.with_name("test_" + script.name)
        for script in scripts
    }
    workflow = root / ".github/workflows/workflow-lint.yml"
    if not workflow.is_file():
        return []
    entries = selftests.workflow_entries(workflow, root)
    selected = [entry for entry in entries if Path(entry["name"]) in tests]
    if len(selected) != len(tests) or selftests.drop_compiling(selected):
        return []
    return selected


def run_script_tests(root: Path, build: Path, ctests: list[str], scripts: list[dict],
                     budget: float, jobs: int) -> int:
    script_results = selftests.run(scripts, repo=root, jobs=jobs) if scripts else []
    failures = [result for result in script_results
                if result["returncode"] or result.get("skipped")]
    for result in failures:
        print(result["output"], file=sys.stderr)
    if not ctests:
        return int(bool(failures))
    with tempfile.TemporaryDirectory(prefix="prepush-affected-") as junit:
        results = runner.run_budgeted(build, ctests, budget, jobs, "", Path(junit),
                                      chunk=max(8 * jobs, 16))
    return int(bool(failures) or set(results["passed"]) != set(ctests))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--base", default="origin/main")
    parser.add_argument("--build-dir")
    parser.add_argument("--budget-secs", type=float, default=600.0)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args(argv)
    root = args.root.resolve()
    build = find_build(root, args.build_dir)
    if build is None:
        print("prepush-affected-tests: NOT CHECKED: no configured build tree; "
              "run tools/scripts/gates.sh --bootstrap origin/main", file=sys.stderr)
        return NO_CONFIGURED_BUILD
    try:
        selection = inventory.project_working_diff(
            build, root, args.base, families=affected_targets.local_families(root))
        paths = runner.diff_paths(args.base, "HEAD", root)
        scripts = workflow_script_tests(root, paths)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"prepush-affected-tests: cannot read the test plan: {error}", file=sys.stderr)
        return UNBUILT
    # With no CTest mapping, paired workflow tests can still cover the diff.
    # A different fallback (such as an unreadable codemodel) cannot prove this.
    workflow_only = (scripts and selection.total_tests
                     and selection.reason == inventory.UNMAPPED_PROJECTION)
    script_plan = (workflow_only or selection.script_tests_only) and not selection.test_targets
    targets = [] if script_plan else selection.test_targets or selection.targets
    scripts = scripts if script_plan else []
    sources = set(selection.target_sources)
    if scripts:
        sources.add("family")
    if selection.tests and not sources:
        sources.add("artifact")
    print(
        f"prepush-affected-tests: plan={len(targets)} targets/{len(selection.tests) + len(scripts)} "
        f"tests source={','.join(sorted(sources)) or 'none'}",
        file=sys.stderr,
    )
    if script_plan:
        return run_script_tests(root, build, selection.tests, scripts, args.budget_secs, args.jobs)
    build_rc = build_affected_targets(root, build, targets)
    if build_rc:
        return build_rc
    command = [
        sys.executable, str(root / "tools/ci/pr_head_affected_tests.py"),
        "--build-dir", str(build), "--base", args.base, "--head", "HEAD",
        "--budget-secs", str(args.budget_secs), "--jobs", str(args.jobs),
    ]
    return subprocess.run(command, cwd=root, check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
