#!/usr/bin/env python3
"""List local suites covered by required CI for the proposed PR to main."""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys

from workflow_lint_scope import decide

ROOT = Path(__file__).resolve().parents[2]
MANIFEST = ROOT / "tools/ci/ci_covered_suites.json"
CONTEXTS = {
    "manifest": "Enforce version & skill sync",
    "sync-job": "Enforce version & skill sync",
    "pr-fast": "drift-fast",
    "workflow-lint": "workflow-lint",
}


def load_suites() -> dict:
    data = json.loads(MANIFEST.read_text(encoding="utf-8"))
    suites = data["suites"]
    if data["schema_version"] != 1 or {k: v["context"] for k, v in suites.items()} != CONTEXTS:
        raise ValueError("expected one required CI context for each covered local suite")
    for name, suite in suites.items():
        if bool(suite.get("scope")) != (name == "workflow-lint"):
            raise ValueError(f"{name}: unexpected scope")
        if not (ROOT / suite["selection"]).is_file():
            raise ValueError(f"{name}: missing suite selection")
    return suites


def git(*args: str) -> bytes:
    return subprocess.check_output(["git", *args], cwd=ROOT)


def workflow_lint_in_scope(base: str, scope: str) -> bool:
    # The required scope job reads its policy from main.
    try:
        trusted = git("rev-parse", "--verify", "origin/main").decode().strip()
        if git("rev-parse", "--verify", base).decode().strip() != trusted:
            return False
        for script in ("workflow_lint_scope.py", "release_path_changed.py"):
            path = f"tools/ci/{script}"
            if git("show", f"{trusted}:{path}") != (ROOT / path).read_bytes():
                return False
        text = git("show", f"{trusted}:{scope}").decode()
        globs = [line.split("#", 1)[0].strip() for line in text.splitlines()]
        changed = git("diff", "--name-only", "--no-renames", "-z", f"{trusted}...HEAD").split(b"\0")
    except (OSError, subprocess.CalledProcessError, UnicodeError):
        return False
    return decide([p.decode(errors="surrogateescape") for p in changed if p], [g for g in globs if g])


def main(base: str) -> int:
    try:
        suites = load_suites()
    except (OSError, ValueError, KeyError, AttributeError, TypeError) as exc:
        print(f"gates: invalid CI suite coverage: {exc}", file=sys.stderr)
        return 2
    for name, suite in suites.items():
        if "scope" not in suite or workflow_lint_in_scope(base, suite["scope"]):
            print(f"{name}\t{suite['context']}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
