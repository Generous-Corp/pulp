#!/usr/bin/env python3
"""Reader and fail-closed validator for the repository's Vellum lock."""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import tarfile
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ROOT / "tools" / "scripts"
LOCK = ROOT / "pulp.lock"
HEX40 = re.compile(r"^([0-9a-f]{64}|[0-9a-f]{40})$")
HEX64 = re.compile(r"^[0-9a-f]{64}$")
TAG = re.compile(r"^v[0-9]+\.[0-9]+\.[0-9]+$")


def _reject_repeated_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    seen: set[str] = set()
    for key, _ in pairs:
        if key in seen:
            raise ValueError(f"repeated JSON key {key!r}")
        seen.add(key)
    return dict(pairs)


def loads(text: str) -> dict[str, Any]:
    """Decode a lock or payload manifest without silently accepting duplicate keys."""
    value = json.loads(text, object_pairs_hook=_reject_repeated_keys)
    if not isinstance(value, dict):
        raise ValueError("lock root must be an object")
    return value


def load(path: Path = LOCK) -> dict[str, Any]:
    try:
        return loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise ValueError(f"cannot read {path}: {exc}") from exc


def validate(lock: dict[str, Any], *, tag_sha: str | None = None,
             sdk_archive: Path | None = None, gpu_archive: Path | None = None,
             platform: str = "darwin-arm64") -> list[str]:
    errors: list[str] = []
    if set(lock) != {"schema", "vellum", "render_toolchain"}:
        errors.append("lock has unknown or missing top-level fields")
    if lock.get("schema") != "pulp.lock.v2":
        errors.append("schema must be pulp.lock.v2")
    vellum = lock.get("vellum")
    if not isinstance(vellum, dict):
        return [*errors, "vellum must be an object"]
    if set(vellum) != {"tag", "sha", "sdk", "gpu_runtime"}:
        errors.append("vellum must contain exactly tag, sha, sdk and gpu_runtime")
    tag, sha = vellum.get("tag"), vellum.get("sha")
    if not isinstance(tag, str) or not TAG.fullmatch(tag):
        errors.append("vellum.tag must be a release tag such as v0.2.0")
    if not isinstance(sha, str) or not HEX40.fullmatch(sha):
        errors.append("vellum.sha must be lowercase 40- or 64-hex")
    entries = {}
    for kind, fields in (("sdk", {"url", "digest", "manifest_digest"}),
                         ("gpu_runtime", {"digest"})):
        platforms = vellum.get(kind)
        if not isinstance(platforms, dict):
            errors.append(f"vellum.{kind} must be a platform map")
            continue
        for key, entry in platforms.items():
            label = f"vellum.{kind}.{key}"
            if not re.fullmatch(r"wasm32|[a-z0-9]+(?:-[a-z0-9_]+)+", key):
                errors.append(f"{label} has an invalid platform key")
            if not isinstance(entry, dict) or set(entry) != fields:
                errors.append(f"{label} must contain exactly {', '.join(sorted(fields))}")
            if not isinstance(entry, dict):
                continue
            for field in sorted(fields):
                value = entry.get(field)
                if field == "url":
                    if not isinstance(value, str) or not value.startswith("https://"):
                        errors.append(f"{label}.url must be an https URL")
                elif not isinstance(value, str) or not HEX64.fullmatch(value):
                    errors.append(f"{label}.{field} must be lowercase 64-hex")
            if key == platform:
                entries[kind] = entry
    render = lock.get("render_toolchain")
    if not isinstance(render, dict) or set(render) != {"lock_digest"}:
        errors.append("render_toolchain must contain exactly lock_digest")
    elif not isinstance(render.get("lock_digest"), str) or not HEX64.fullmatch(render["lock_digest"]):
        errors.append("render_toolchain.lock_digest must be lowercase 64-hex")
    if tag_sha is not None and isinstance(sha, str) and sha != tag_sha:
        errors.append(f"vellum.tag resolves to {tag_sha}, but lock pins {sha}")
    for path, field in ((sdk_archive, "sdk"), (gpu_archive, "gpu_runtime")):
        if path is None:
            continue
        entry = entries.get(field)
        if entry is None:
            errors.append(f"pulp.lock has no Vellum {field} for {platform}")
            continue
        try:
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
        except OSError as exc:
            errors.append(f"cannot hash {path}: {exc}")
            continue
        if digest != entry.get("digest"):
            errors.append(f"{field} digest mismatch: lock {entry.get('digest')}, file {digest}")
    if sdk_archive is not None and not errors:
        # The staging manifest the archive produces is what an install checks a
        # staged copy against; the lock anchors it.
        if str(SCRIPTS) not in sys.path:
            sys.path.append(str(SCRIPTS))
        from bundle_vellum_sdk import archive_manifest_digest  # noqa: PLC0415
        try:
            manifest = archive_manifest_digest(sdk_archive, entries["sdk"]["digest"],
                                               platform=platform, source_commit=sha)
        except (OSError, ValueError, tarfile.TarError) as exc:
            return [*errors, f"cannot stage {sdk_archive} to hash its manifest: {exc}"]
        if manifest != entries["sdk"].get("manifest_digest"):
            errors.append(f"manifest_digest mismatch: lock {entries['sdk'].get('manifest_digest')}, "
                          f"archive's staging manifest {manifest}")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--lock", type=Path, default=LOCK)
    parser.add_argument("--tag-sha")
    parser.add_argument("--sdk-archive", type=Path)
    parser.add_argument("--gpu-runtime-archive", type=Path)
    parser.add_argument("--platform", default="darwin-arm64")
    args = parser.parse_args()
    try:
        errors = validate(load(args.lock), tag_sha=args.tag_sha,
                          sdk_archive=args.sdk_archive, gpu_archive=args.gpu_runtime_archive,
                          platform=args.platform)
    except ValueError as exc:
        print(f"pulp.lock: {exc}")
        return 1
    for error in errors:
        print(f"pulp.lock: {error}")
    if errors:
        return 1
    print(f"pulp.lock: valid ({args.lock})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
