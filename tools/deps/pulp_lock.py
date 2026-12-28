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

PROVENANCE_SCHEMA = "pulp.vellum-release-provenance.v1"
PROVENANCE_EVIDENCE_FIELDS = {
    "release_assets_verification",
    "release_trust",
    "immutable_release_preflight",
    "sha256sums",
}


def _reject_repeated_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    seen: set[str] = set()
    for key, _ in pairs:
        if key in seen:
            raise ValueError(f"repeated JSON key {key!r}")
        seen.add(key)
    return dict(pairs)


def load(path: Path = LOCK) -> dict[str, Any]:
    try:
        value = json.loads(
            path.read_text(encoding="utf-8"), object_pairs_hook=_reject_repeated_keys
        )
    except (OSError, ValueError) as exc:
        raise ValueError(f"cannot read {path}: {exc}") from exc
    if not isinstance(value, dict):
        raise ValueError("lock root must be an object")
    return value


def _validate_release_provenance(provenance: Any, expected_tag: str | None = None, expected_commit: str | None = None) -> list[str]:
    """Validate the optional trusted Vellum release evidence bound into the lock.

    A lock without this block remains readable for historical fixtures and older
    local consumers.  Once present, the block is deliberately strict so a
    release pin cannot silently lose the tag-object, immutability, archive, or
    SDK staging-manifest evidence that justified it.
    """
    errors: list[str] = []
    if not isinstance(provenance, dict):
        return ["provenance must be an object"]
    required = {
        "schema", "repository", "tag", "tag_object_sha", "tag_object_type",
        "peeled_commit", "release_immutable", *PROVENANCE_EVIDENCE_FIELDS,
        "archive_count", "archives",
    }
    if set(provenance) != required:
        errors.append("provenance has unknown or missing fields")
    if provenance.get("schema") != PROVENANCE_SCHEMA:
        errors.append(f"provenance.schema must be {PROVENANCE_SCHEMA}")
    if provenance.get("repository") != "Generous-Corp/vellum":
        errors.append("provenance.repository must be Generous-Corp/vellum")
    if not isinstance(provenance.get("tag"), str) or not TAG.fullmatch(provenance["tag"]):
        errors.append("provenance.tag must be a release tag such as v0.2.0")
    elif expected_tag is not None and provenance["tag"] != expected_tag:
        errors.append("provenance.tag must match vellum.tag")
    for field in ("tag_object_sha", "peeled_commit"):
        value = provenance.get(field)
        if not isinstance(value, str) or not HEX40.fullmatch(value):
            errors.append(f"provenance.{field} must be lowercase 40- or 64-hex")
    if provenance.get("tag_object_type") != "tag":
        errors.append("provenance.tag_object_type must be tag")
    if expected_commit is not None and provenance.get("peeled_commit") != expected_commit:
        errors.append("provenance.peeled_commit must match vellum.sha")
    if provenance.get("release_immutable") is not True:
        errors.append("provenance.release_immutable must be true")
    if not isinstance(provenance.get("archive_count"), int) or provenance["archive_count"] < 1:
        errors.append("provenance.archive_count must be a positive integer")
    for field in PROVENANCE_EVIDENCE_FIELDS:
        entry = provenance.get(field)
        if not isinstance(entry, dict) or set(entry) != {"asset", "sha256"}:
            errors.append(f"provenance.{field} must contain exactly asset and sha256")
            continue
        if not isinstance(entry.get("asset"), str) or not entry["asset"]:
            errors.append(f"provenance.{field}.asset must be a non-empty string")
        if not isinstance(entry.get("sha256"), str) or not HEX64.fullmatch(entry["sha256"]):
            errors.append(f"provenance.{field}.sha256 must be lowercase 64-hex")
    archives = provenance.get("archives")
    if not isinstance(archives, dict) or len(archives) != provenance.get("archive_count"):
        errors.append("provenance.archive_count must equal the number of archives")
        archives = archives if isinstance(archives, dict) else {}
    for name, archive in archives.items():
        label = f"provenance.archives.{name}"
        if not isinstance(name, str) or not name.endswith(".tar.gz"):
            errors.append(f"{label} has an invalid archive name")
        if not isinstance(archive, dict):
            errors.append(f"{label} must be an object")
            continue
        required_archive = {"kind", "platform", "sha256", "github_digest", "size"}
        if archive.get("kind") == "sdk":
            required_archive.add("manifest_digest")
        if set(archive) != required_archive:
            errors.append(f"{label} has unknown or missing fields")
        if archive.get("kind") not in {"sdk", "gpu_runtime"}:
            errors.append(f"{label}.kind must be sdk or gpu_runtime")
        if not isinstance(archive.get("platform"), str) or not archive.get("platform"):
            errors.append(f"{label}.platform must be a non-empty string")
        for field in ("sha256", "manifest_digest"):
            if field in archive and (not isinstance(archive[field], str) or not HEX64.fullmatch(archive[field])):
                errors.append(f"{label}.{field} must be lowercase 64-hex")
        github = archive.get("github_digest")
        if not isinstance(github, str) or github != f"sha256:{archive.get('sha256', '')}":
            errors.append(f"{label}.github_digest must match sha256")
        if not isinstance(archive.get("size"), int) or archive["size"] <= 0:
            errors.append(f"{label}.size must be a positive integer")
    return errors


def validate(lock: dict[str, Any], *, tag_sha: str | None = None,
             sdk_archive: Path | None = None, gpu_archive: Path | None = None,
             platform: str = "darwin-arm64") -> list[str]:
    errors: list[str] = []
    top_level = {"schema", "vellum", "render_toolchain", "provenance"}
    if not {"schema", "vellum", "render_toolchain"} <= set(lock) or not set(lock) <= top_level:
        errors.append("lock has unknown or missing top-level fields")
    if lock.get("schema") != "pulp.lock.v2":
        errors.append("schema must be pulp.lock.v2")
    vellum = lock.get("vellum")
    if not isinstance(vellum, dict):
        return [*errors, "vellum must be an object"]
    if set(vellum) != {"tag", "sha", "sdk", "gpu_runtime"}:
        errors.append("vellum must contain exactly tag, sha, sdk and gpu_runtime")
    if "provenance" in lock:
        provenance = lock["provenance"] if isinstance(lock, dict) else None
        errors.extend(_validate_release_provenance(provenance, vellum.get("tag") if isinstance(vellum, dict) else None, vellum.get("sha") if isinstance(vellum, dict) else None))
        if isinstance(provenance, dict) and isinstance(lock.get("vellum"), dict):
            if provenance.get("peeled_commit") != lock["vellum"].get("sha"):
                errors.append("provenance.peeled_commit must match vellum.sha")
            archives = provenance.get("archives")
            if isinstance(archives, dict):
                for archive in archives.values():
                    if not isinstance(archive, dict):
                        continue
                    kind, platform = archive.get("kind"), archive.get("platform")
                    entry = lock["vellum"].get(kind, {}).get(platform) if isinstance(lock["vellum"].get(kind), dict) else None
                    if not isinstance(entry, dict):
                        errors.append(f"provenance archive has no matching vellum.{kind}.{platform}")
                        continue
                    if archive.get("sha256") != entry.get("digest"):
                        errors.append(f"provenance archive digest does not match vellum.{kind}.{platform}")
                    if kind == "sdk" and archive.get("manifest_digest") != entry.get("manifest_digest"):
                        errors.append(f"provenance archive manifest does not match vellum.sdk.{platform}")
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
            manifest = archive_manifest_digest(sdk_archive, entries["sdk"]["digest"])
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
