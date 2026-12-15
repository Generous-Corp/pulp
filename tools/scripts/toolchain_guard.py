#!/usr/bin/env python3
"""Reject copyable instruction text that bypasses the managed toolchain."""

from __future__ import annotations

import importlib.util
import re
import sys
from pathlib import Path

_HERE = Path(__file__).resolve().parent
_SPEC = importlib.util.spec_from_file_location(
    "build_parallelism_guard", _HERE / "build_parallelism_guard.py")
_BUILD_GUARD = importlib.util.module_from_spec(_SPEC)
assert _SPEC.loader is not None
_SPEC.loader.exec_module(_BUILD_GUARD)

REPO_ROOT = _BUILD_GUARD.REPO_ROOT
SKIP = re.compile(r"toolchain-guard:\s*skip(?:\s+(?P<reason>\S.*?))?\s*$", re.IGNORECASE)
VERSIONED_INTERPRETER = re.compile(
    r"\b(?:python(?:2|3)?|ruby|perl|node|php|java|go|rustc|clang(?:\+\+)?|gcc|cmake|cargo)\d+\.\d+\b",
    re.IGNORECASE,
)
ABSOLUTE_TOOL_PATH = re.compile(
    r"(?<![\w.-])(?:~|/)(?:[A-Za-z0-9._~+@%=,<>{}-]+/)*bin/"
    r"(?:python(?:2|3)?|ruby|perl|node|npm|php|java|go|rustc|clang(?:\+\+)?|gcc|g\+\+|cmake|cargo|ninja|meson)"
    r"(?:\d+(?:\.\d+)*)?(?![\w.-])",
    re.IGNORECASE,
)


def iter_default_targets() -> list[Path]:
    """Return the agent instruction surfaces: root CLAUDE.md/AGENTS.md and skill docs."""
    targets = [REPO_ROOT / name for name in ("CLAUDE.md", "AGENTS.md") if (REPO_ROOT / name).is_file()]
    skills = REPO_ROOT / ".agents" / "skills"
    if skills.is_dir():
        targets.extend(sorted(skills.rglob("*.md")))
    return targets


def scan_file(path: Path) -> list[tuple[int, str, str]]:
    """Return ``(line, text, kind)`` findings for one instruction surface."""
    # An unreadable surface is not a clean one: the OSError propagates and main
    # reports it as CANNOT MEASURE rather than as a pass.
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()

    findings: list[tuple[int, str, str]] = []
    for lineno, line in enumerate(lines, start=1):
        waiver = SKIP.search(line)
        if waiver:
            if not waiver.group("reason"):
                findings.append((lineno, line, "skip-without-reason"))
            else:
                continue
        matches = [
            *ABSOLUTE_TOOL_PATH.finditer(line),
            *VERSIONED_INTERPRETER.finditer(line),
        ]
        for match in matches:
            findings.append((lineno, line, "banned-path" if match.re is ABSOLUTE_TOOL_PATH else "versioned-interpreter"))
    return findings


def main(argv: list[str]) -> int:
    args = argv[1:]
    if "--list" in args:
        for path in iter_default_targets():
            print(path.relative_to(REPO_ROOT))
        return 0
    targets = [Path(arg) for arg in args] if args else iter_default_targets()
    missing = [str(path) for path in targets if not path.is_file()]
    if missing:
        print("toolchain_guard: CANNOT MEASURE - unreadable path(s): " + ", ".join(missing), file=sys.stderr)
        return 2
    if not targets:
        print("toolchain_guard: CANNOT MEASURE - no instruction surfaces found", file=sys.stderr)
        return 2

    findings = []
    for path in targets:
        try:
            scanned = scan_file(path)
        except OSError as error:
            print(f"toolchain_guard: CANNOT MEASURE - could not read {path}: {error}", file=sys.stderr)
            return 2
        for lineno, line, kind in scanned:
            try:
                relative = path.relative_to(REPO_ROOT)
            except ValueError:
                relative = path
            findings.append(f"{relative}:{lineno}: {kind}: {line.strip()}")
    if findings:
        print("toolchain_guard: FAIL - managed toolchain instruction violations:", file=sys.stderr)
        print("\n".join(f"  {finding}" for finding in findings), file=sys.stderr)
        return 1
    print(f"toolchain_guard: OK - {len(targets)} instruction surface(s) scanned.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
