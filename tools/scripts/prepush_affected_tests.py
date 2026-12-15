#!/usr/bin/env python3
"""Run the PR-head affected-test contract before a local push.

The merge-group macOS job is the first place many PR-owned tests used to run.
That made a deterministic test failure eject every entry in the batch.  On a
light authoring host, reuse the same bounded selector used by CI while the
head is still cheap to repair.  A host without a configured build reports a
visible skip, never a false pass; the required CI lane remains authoritative.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

# One exit code for every way the build step could not run. The hook reads 1 as
# a failed test and 77 as NOT CHECKED, so a build's own status is never forwarded.
UNBUILT = 2


def find_build(root: Path, requested: str | None) -> Path | None:
    candidates = [Path(requested)] if requested else []
    candidates.extend(root / name for name in ("build", "build-release", "build-debug"))
    for candidate in candidates:
        if candidate.is_dir() and (candidate / "CMakeCache.txt").is_file():
            return candidate.resolve()
    return None


def build_affected_targets(root: Path, build: Path, base: str) -> int:
    """Materialize the targets selected for this checkout before CTest runs."""
    pulp = os.environ.get("PULP_CLI", "pulp")
    if build.resolve() != (root / "build").resolve():
        # `pulp build` configures and builds `<root>/build` only, so building
        # for a tree it cannot target would test stale binaries.
        print(
            f"prepush-affected-tests: UNBUILT — {build} is not <root>/build, the "
            "only tree `pulp build` builds.",
            file=sys.stderr,
        )
        return UNBUILT
    env = {**os.environ, "PULP_BUILD_DIR": str(build)}
    try:
        selection = subprocess.run(
            [pulp, "affected", "--json", "--base", base, "--build-dir", str(build)],
            cwd=root,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            check=False,
        )
    except OSError as exc:
        print(f"prepush-affected-tests: UNBUILT — cannot run {pulp}: {exc}", file=sys.stderr)
        return UNBUILT
    if selection.returncode != 0:
        print(
            "prepush-affected-tests: UNBUILT — pulp affected could not determine "
            f"the focused targets (exit {selection.returncode}).",
            file=sys.stderr,
        )
        return UNBUILT
    try:
        plan = json.loads(selection.stdout)
    except json.JSONDecodeError as exc:
        print(
            "prepush-affected-tests: UNBUILT — pulp affected returned invalid JSON: "
            f"{exc}",
            file=sys.stderr,
        )
        return UNBUILT
    if plan.get("mode") != "focused":
        return 0
    targets = plan.get("targets")
    if not isinstance(targets, list) or not all(isinstance(target, str) for target in targets):
        print(
            "prepush-affected-tests: UNBUILT — focused pulp affected output has no "
            "target list.",
            file=sys.stderr,
        )
        return UNBUILT
    if not targets:
        return 0
    command = [pulp, "build"]
    for target in targets:
        command.extend(("--target", target))
    try:
        built = subprocess.run(command, cwd=root, env=env, check=False)
    except OSError as exc:
        print(f"prepush-affected-tests: UNBUILT — cannot run {pulp}: {exc}", file=sys.stderr)
        return UNBUILT
    if built.returncode != 0:
        print(
            "prepush-affected-tests: UNBUILT — pulp build could not materialize "
            f"{len(targets)} affected target(s) (exit {built.returncode}).",
            file=sys.stderr,
        )
        return UNBUILT
    print(
        f"prepush-affected-tests: built {len(targets)} affected target(s) before tests",
        file=sys.stderr,
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--base", default="origin/main")
    parser.add_argument("--build-dir")
    parser.add_argument("--budget-secs", type=float, default=600.0)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args(argv)
    root = args.root.resolve()
    build = find_build(root, args.build_dir or os.environ.get("PULP_GATES_BUILD_DIR"))
    if build is None:
        print(
            "prepush-affected-tests: SKIPPED — no configured build tree; "
            "run `pulp build` (or use a light host/VM) before pushing.",
            file=sys.stderr,
        )
        return 77
    build_rc = build_affected_targets(root, build, args.base)
    if build_rc:
        return build_rc
    runner = root / "tools" / "ci" / "pr_head_affected_tests.py"
    command = [
        sys.executable,
        str(runner),
        "--build-dir",
        str(build),
        "--base",
        args.base,
        "--head",
        "HEAD",
        "--budget-secs",
        str(args.budget_secs),
        "--jobs",
        str(args.jobs),
        # A configured but unbuilt tree cannot run every selected test; say so
        # instead of reporting the missing artifact as a failure. CI never sets this.
        "--unbuilt-not-checked",
    ]
    print(f"prepush-affected-tests: running against {args.base} from {build}", file=sys.stderr)
    return subprocess.run(command, cwd=root, check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
