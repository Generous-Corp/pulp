#!/usr/bin/env python3
"""Keep the import observer on Pulp's narrow render observer boundary.

The importer tool may use Pulp's render abstractions, but provider headers and
opaque Dawn handles belong in the render implementation. These negative
controls fail if the tool starts reaching into Skia/Dawn/WebGPU again.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import sys

INCLUDES = re.compile(r'^\s*#\s*(?:include|import)\s*[<"]([^>"]+)[>"]', re.MULTILINE)
PROVIDER_INCLUDE = re.compile(r'(^|/)(dawn|webgpu|skia)/|^(include|modules|src)/')
FORBIDDEN = (
    "wgpu::",
    "dawn::",
    "skgpu::",
    "dawn_device_handle",
    "dawn_instance_handle",
    "dawn_queue_handle",
    "static_cast<wgpu",
)
REQUIRED = (
    '"render_observer_private.hpp"',
    "render_observer::inject_device_loss",
    "render_observer::device_lost",
    "render_observer::toolchain_versions",
)


def git(root: Path, *args: str) -> list[str]:
    """Lines from a git command; git grep's exit 1 means no match."""
    result = subprocess.run(["git", *args], cwd=root, capture_output=True, text=True, encoding="utf-8")
    if result.returncode not in (0, 1) or (result.returncode == 1 and args[0] != "grep"):
        raise SystemExit(f"git {args[0]} failed in {root}: {result.stderr.strip()}")
    return [line for line in result.stdout.splitlines() if line]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", required=True, type=Path)
    args = parser.parse_args()
    source = args.source.read_text(encoding="utf-8")
    errors = [f"forbidden provider reach-through: {token}" for token in FORBIDDEN if token in source]
    errors.extend(f"forbidden provider include: {header}" for header in INCLUDES.findall(source)
                  if PROVIDER_INCLUDE.search(header))
    errors.extend(f"missing observer API use: {token}" for token in REQUIRED if token not in source)
    repository_root = args.source.resolve().parents[2]
    # Git lists and searches the exported headers (tracked and untracked, not
    # ignored), so git grep scans them instead of Python walking core/*/include
    # and reading every header.
    headers = [":(glob)core/*/include/**/*.h", ":(glob)core/*/include/**/*.hpp"]
    listed = git(repository_root, "ls-files", "--cached", "--others", "--exclude-standard", "--", *headers)
    if not listed:
        errors.append("no exported headers listed under core/*/include; the seam check saw nothing")
    exported = {name for name in listed
                if Path(name).name in {"render_observer.hpp", "render_observer_private.hpp"}}
    exported.update(git(repository_root, "grep", "--untracked", "-l", "-F", "-e", "RenderToolchainVersions",
                        "-e", "namespace render_observer", "--", *headers))
    errors.extend(f"observer seam must stay private, found exported header: {repository_root / name}"
                  for name in sorted(exported))
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    print("design-ir-observe provider boundary: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
