#!/usr/bin/env python3
"""Validate and optionally stage a Darwin gpu-runtime Vellum commit."""
from __future__ import annotations

import argparse
import json
import re
import urllib.request
from pathlib import Path

COMMIT_RE = re.compile(r"^[0-9a-f]{40}$")
# The files stage_pins rewrites, relative to the source root.
PINNED_FILES = ("pulp.lock", "tools/deps/manifest.json")
VERSION_RE = re.compile(r"^    VERSION ([0-9]+\.[0-9]+\.[0-9]+)$", re.MULTILINE)


def read_remote(commit: str, path: str) -> str:
    url = f"https://raw.githubusercontent.com/Generous-Corp/vellum/{commit}/{path}"
    try:
        with urllib.request.urlopen(url, timeout=30) as response:
            return response.read().decode("utf-8")
    except Exception as error:
        raise SystemExit(f"cannot read Vellum {path} at gpu_runtime_commit {commit}: {error}") from error


def read_commit(source: Path) -> str:
    payload = json.loads((source / "pulp.lock").read_text(encoding="utf-8"))
    commit = payload.get("vellum", {}).get("sha", "")
    if not COMMIT_RE.fullmatch(commit):
        raise SystemExit(f"pulp.lock vellum.sha is not a full 40-hex commit: {commit!r}")
    return commit


def replace_once(text: str, pattern: str, replacement: str, label: str) -> str:
    updated, count = re.subn(pattern, replacement, text, count=1, flags=re.MULTILINE)
    if count != 1:
        raise SystemExit(f"could not update {label}")
    return updated


def stage_pins(source: Path, commit: str, version: str) -> None:
    lock_path = source / "pulp.lock"
    lock = lock_path.read_text(encoding="utf-8")
    lock = replace_once(lock, r'("vellum"\s*:\s*\{\s*\n\s*"tag"\s*:\s*")v[0-9]+\.[0-9]+\.[0-9]+("\s*,)',
                        rf'\g<1>v{version}\g<2>', "pulp.lock vellum.tag")
    lock = replace_once(lock, r'("vellum"\s*:\s*\{[\s\S]*?"sha"\s*:\s*")[0-9a-f]{40}(["]\s*,)',
                        rf'\g<1>{commit}\g<2>', "pulp.lock vellum.sha")
    lock_path.write_text(lock, encoding="utf-8")

    manifest_path = source / "tools/deps/manifest.json"
    manifest = manifest_path.read_text(encoding="utf-8")
    start = manifest.find('"name": "vellum-gpu-runtime"')
    if start < 0:
        raise SystemExit("tools/deps/manifest.json has no vellum-gpu-runtime row")
    end = manifest.find('\n    {', start + 1)
    if end < 0:
        end = len(manifest)
    row = manifest[start:end]
    row = replace_once(row, r'("version"\s*:\s*")[^"]+("\s*,)', rf'\g<1>{version} ({commit[:8]})\g<2>',
                       "manifest vellum-gpu-runtime.version")
    row = replace_once(row, r'("ref"\s*:\s*")[0-9a-f]{40}(")', rf'\g<1>{commit}\g<2>',
                       "manifest vellum-gpu-runtime.ref")
    row = replace_once(row, r'("commit"\s*:\s*")[0-9a-f]{40}(")', rf'\g<1>{commit}\g<2>',
                       "manifest vellum-gpu-runtime.commit")
    manifest_path.write_text(manifest[:start] + row + manifest[end:], encoding="utf-8")


def prepare(source: Path, platform: str, requested: str, renderer_sha256: str) -> tuple[str, str]:
    if platform != "darwin-arm64" and requested:
        raise SystemExit("gpu_runtime_commit is valid only for darwin-arm64")
    if requested and not COMMIT_RE.fullmatch(requested):
        raise SystemExit("gpu_runtime_commit must be a full 40-hex Generous-Corp/vellum commit")
    commit = requested or read_commit(source)
    lock = json.loads(read_remote(commit, "gpu-runtime/renderer-lock.json"))
    actual = lock.get("platforms", {}).get("macos-arm64", {}).get("sha256", "")
    if actual != renderer_sha256:
        raise SystemExit(
            f"gpu_runtime_commit {commit} renderer lock digest {actual} does not match fetched renderer {renderer_sha256}")
    cmake = read_remote(commit, "CMakeLists.txt")
    match = VERSION_RE.search(cmake)
    if not match:
        raise SystemExit(f"cannot read Vellum version from CMakeLists.txt at gpu_runtime_commit {commit}")
    version = match.group(1)
    if requested:
        stage_pins(source, commit, version)
    return commit, version


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-root", type=Path, default=Path("."))
    parser.add_argument("--platform", required=True)
    parser.add_argument("--commit", default="")
    parser.add_argument("--renderer-sha256", required=True)
    parser.add_argument("--github-env", type=Path)
    args = parser.parse_args()
    commit, version = prepare(args.source_root, args.platform, args.commit, args.renderer_sha256)
    print(f"gpu_runtime_commit={commit} version={version}")
    if args.github_env:
        with args.github_env.open("a", encoding="utf-8") as output:
            print(f"GPU_RUNTIME_COMMIT={commit}", file=output)
            print(f"GPU_RUNTIME_VERSION={version}", file=output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
