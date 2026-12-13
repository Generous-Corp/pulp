#!/usr/bin/env python3
"""Verify exact SDK capability handoffs for distinct release and development producers."""

from __future__ import annotations

import hashlib
import json
import os
import tempfile
from pathlib import Path
from typing import Any

from json_schema_lite import UnsupportedKeyword, validate


# Version 2 records ui_from_vellum, and its importer is null exactly when that
# is true. Version 1 handoffs come only from SDKs with Pulp's own UI and always
# carry an importer object; a v1 reader keeps that guarantee because nothing
# writes v1 any more.
SCHEMA = "pulp.agent-capability-handoff.v2"
SCHEMA_V1 = "pulp.agent-capability-handoff.v1"
HANDOFF_PATH = Path("share/pulp/agent-capability-handoff.json")
HANDOFF_SCHEMA_PATH = Path("share/pulp/agent-capability-handoff.schema.json")
CAPABILITIES_PATH = Path("share/pulp/agent-capabilities.json")
CAPABILITIES_SCHEMA_PATH = Path("share/pulp/agent-capabilities.schema.json")
IMPORTER_RUNTIME_ROOT = Path("bin/browser_capture-v1")
MAX_JSON_BYTES = 16 * 1024 * 1024
MAX_IMPORTER_RUNTIME_BYTES = 256 * 1024 * 1024


class HandoffError(RuntimeError):
    pass


def importer_path(platform: str) -> Path:
    if platform.startswith("windows-"):
        return Path("bin/pulp-import-design.exe")
    if platform.startswith(("darwin-", "linux-")):
        return Path("bin/pulp-import-design")
    raise HandoffError(f"unsupported SDK platform: {platform!r}")


def _installed_importer_runtime(
    prefix: Path, expected_paths: set[str]
) -> dict[str, bytes]:
    # The importer runtime is intentionally a small set of files under the
    # browser-capture directory plus any declared sibling modules (currently
    # `bin/jsx-runtime/materialized_binding_contract.mjs`). Read exactly the
    # selected paths and reject both missing files and undeclared additions so
    # the handoff cannot bless a partial or stale runtime tree.
    normalized_paths: set[str] = set()
    for value in expected_paths:
        path = Path(value)
        if path.is_absolute() or ".." in path.parts:
            raise HandoffError(f"invalid importer runtime path: {value!r}")
        normalized_paths.add(path.as_posix())
    if not normalized_paths:
        raise HandoffError("empty importer runtime contract")

    roots = {prefix / Path(value).parent for value in normalized_paths}
    actual: dict[str, bytes] = {}
    for root in sorted(roots, key=lambda path: path.as_posix()):
        try:
            children = sorted(root.rglob("*"))
        except OSError as exc:
            raise HandoffError(f"cannot read importer runtime {root}: {exc}") from exc
        if not root.is_dir() or not children:
            raise HandoffError(
                f"installed importer runtime does not match the selected contract: {root}"
            )
        for path in children:
            if path.is_dir():
                continue
            if not path.is_file():
                raise HandoffError(f"invalid importer runtime member: {path}")
            relative = path.relative_to(prefix).as_posix()
            actual[relative] = _read_bytes(path, limit=MAX_IMPORTER_RUNTIME_BYTES)
    runtime = {path: actual[path] for path in sorted(actual)}
    if set(runtime) != normalized_paths:
        raise HandoffError(
            "installed importer runtime does not match the selected contract"
        )
    return runtime


def _read_bytes(path: Path, *, limit: int = MAX_JSON_BYTES) -> bytes:
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise HandoffError(f"cannot read {path}: {exc}") from exc
    if len(data) > limit:
        raise HandoffError(f"{path} exceeds {limit} bytes")
    return data


def _json(data: bytes, label: str) -> Any:
    try:
        return json.loads(data.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise HandoffError(f"{label} is not valid UTF-8 JSON: {exc}") from exc


def _validate(document: Any, schema: Any, label: str) -> None:
    try:
        problems = validate(document, schema)
    except UnsupportedKeyword as exc:
        raise HandoffError(f"{label} schema cannot be enforced: {exc}") from exc
    if problems:
        raise HandoffError(f"{label} violates its schema: {'; '.join(problems)}")


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _require_no_importer(prefix: Path, platform: str) -> None:
    """An SDK without an importer contract must not ship one either."""
    importer = importer_path(platform)
    shipped = [importer.as_posix()] if (prefix / importer).exists() else []
    for root in (IMPORTER_RUNTIME_ROOT, Path("bin/jsx-runtime"), Path("bin/import-design")):
        if (prefix / root).exists():
            shipped.append(root.as_posix())
    if shipped:
        raise HandoffError(
            "an SDK whose UI comes from Vellum ships no Pulp design importer, but "
            f"this one installs {', '.join(shipped)}"
        )


def build_handoff(
    prefix: Path,
    *,
    sdk_source_sha: str,
    platform: str,
    expected_importer_runtime_paths: set[str] | None,
) -> dict[str, object]:
    """The handoff document for an installed SDK.

    `expected_importer_runtime_paths` is None for an SDK whose UI comes from
    Vellum: it ships no Pulp importer, so the handoff records `importer: null`
    and still binds the agent capability manifest.
    """
    capability_bytes = _read_bytes(prefix / CAPABILITIES_PATH)
    capability_document = _json(capability_bytes, str(CAPABILITIES_PATH))
    capability_schema_bytes = _read_bytes(prefix / CAPABILITIES_SCHEMA_PATH)
    capability_schema = _json(capability_schema_bytes, str(CAPABILITIES_SCHEMA_PATH))
    _validate(capability_document, capability_schema, str(CAPABILITIES_PATH))
    importer_document: dict[str, object] | None = None
    if expected_importer_runtime_paths is None:
        _require_no_importer(prefix, platform)
    else:
        importer = importer_path(platform)
        importer_bytes = _read_bytes(prefix / importer, limit=512 * 1024 * 1024)
        runtime_bytes = _installed_importer_runtime(
            prefix, expected_importer_runtime_paths
        )
        importer_document = {
            "path": importer.as_posix(),
            "sha256": sha256(importer_bytes),
            "runtime": [
                {"path": path, "sha256": sha256(payload)}
                for path, payload in runtime_bytes.items()
            ],
        }
    document: dict[str, object] = {
        "$schema": HANDOFF_SCHEMA_PATH.name,
        "schema": SCHEMA,
        "sdk_source_sha": sdk_source_sha,
        "platform": platform,
        "ui_from_vellum": expected_importer_runtime_paths is None,
        "schemas": {
            "handoff": {
                "path": HANDOFF_SCHEMA_PATH.as_posix(),
                "sha256": "",
            },
            "agent_capabilities": {
                "path": CAPABILITIES_SCHEMA_PATH.as_posix(),
                "sha256": sha256(capability_schema_bytes),
            },
        },
        "importer": importer_document,
        "agent_capabilities": {
            "path": CAPABILITIES_PATH.as_posix(),
            "sha256": sha256(capability_bytes),
            "content": capability_document,
        },
    }
    handoff_schema_bytes = _read_bytes(prefix / HANDOFF_SCHEMA_PATH)
    schemas = document["schemas"]
    assert isinstance(schemas, dict)
    handoff_descriptor = schemas["handoff"]
    assert isinstance(handoff_descriptor, dict)
    handoff_descriptor["sha256"] = sha256(handoff_schema_bytes)
    handoff_schema = _json(handoff_schema_bytes, str(HANDOFF_SCHEMA_PATH))
    _validate(document, handoff_schema, str(HANDOFF_PATH))
    return document


def write_atomically(path: Path, document: dict[str, object]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = json.dumps(document, indent=2, sort_keys=True) + "\n"
    fd, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    temporary_path = Path(temporary)
    try:
        fchmod = getattr(os, "fchmod", None)
        if fchmod is not None:
            fchmod(fd, 0o644)
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(payload)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(temporary_path, path)
    finally:
        temporary_path.unlink(missing_ok=True)


def verify_payload(
    *,
    handoff_bytes: bytes,
    handoff_schema_bytes: bytes,
    importer_bytes: bytes | None,
    importer_runtime_bytes: dict[str, bytes] | None,
    capability_bytes: bytes,
    capability_schema_bytes: bytes,
    expected_sdk_source_sha: str,
    expected_platform: str,
) -> dict[str, object]:
    document = _json(handoff_bytes, str(HANDOFF_PATH))
    if not isinstance(document, dict):
        raise HandoffError(f"{HANDOFF_PATH} must contain an object")
    schemas = document.get("schemas")
    if not isinstance(schemas, dict) or set(schemas) != {
        "handoff", "agent_capabilities"
    }:
        raise HandoffError(f"{HANDOFF_PATH}: schema descriptors are invalid")
    expected_schemas = {
        "handoff": (HANDOFF_SCHEMA_PATH, handoff_schema_bytes),
        "agent_capabilities": (
            CAPABILITIES_SCHEMA_PATH,
            capability_schema_bytes,
        ),
    }
    for name, (path, payload) in expected_schemas.items():
        descriptor = schemas.get(name)
        if not isinstance(descriptor, dict) or set(descriptor) != {"path", "sha256"}:
            raise HandoffError(
                f"{HANDOFF_PATH}: {name} schema descriptor is invalid"
            )
        if descriptor["path"] != path.as_posix():
            raise HandoffError(
                f"{HANDOFF_PATH}: {name} schema path is {descriptor['path']!r}, "
                f"expected {path.as_posix()!r}"
            )
        if descriptor["sha256"] != sha256(payload):
            raise HandoffError(
                f"{HANDOFF_PATH}: {name} schema sha256 does not match installed "
                f"{path}"
            )
    handoff_schema = _json(handoff_schema_bytes, str(HANDOFF_SCHEMA_PATH))
    _validate(document, handoff_schema, str(HANDOFF_PATH))
    if document.get("sdk_source_sha") != expected_sdk_source_sha:
        raise HandoffError(
            f"{HANDOFF_PATH}: sdk_source_sha is {document.get('sdk_source_sha')!r}, "
            f"expected {expected_sdk_source_sha!r}"
        )
    if document.get("platform") != expected_platform:
        raise HandoffError(
            f"{HANDOFF_PATH}: platform is {document.get('platform')!r}, "
            f"expected {expected_platform!r}"
        )
    ships_importer = importer_bytes is not None and importer_runtime_bytes is not None
    version = document.get("schema")
    if version == SCHEMA_V1:
        if not ships_importer:
            raise HandoffError(
                f"{HANDOFF_PATH}: a {SCHEMA_V1} handoff cannot describe an SDK whose "
                f"UI comes from Vellum; it must be {SCHEMA}"
            )
    elif version == SCHEMA:
        if document.get("ui_from_vellum") is ships_importer:
            actual = "is Pulp's own" if ships_importer else "comes from Vellum"
            raise HandoffError(
                f"{HANDOFF_PATH}: records ui_from_vellum "
                f"{str(document.get('ui_from_vellum')).lower()}, but this SDK's UI {actual}"
            )
    else:
        raise HandoffError(f"{HANDOFF_PATH}: unknown handoff schema {version!r}")
    importer = document["importer"]
    capabilities = document["agent_capabilities"]
    assert isinstance(capabilities, dict)
    if not ships_importer:
        # An SDK whose UI comes from Vellum: no importer to bind.
        if importer is not None:
            raise HandoffError(
                f"{HANDOFF_PATH}: records a Pulp design importer, but this SDK's UI "
                "comes from Vellum and it ships none"
            )
    elif importer is None:
        raise HandoffError(
            f"{HANDOFF_PATH}: records no design importer, but this SDK ships "
            f"{importer_path(expected_platform).as_posix()}"
        )
    else:
        _verify_importer(importer, importer_bytes, importer_runtime_bytes, expected_platform)
    _verify_capabilities(capabilities, capability_bytes, capability_schema_bytes)
    return document


def _verify_importer(
    importer: object,
    importer_bytes: bytes,
    importer_runtime_bytes: dict[str, bytes],
    expected_platform: str,
) -> None:
    assert isinstance(importer, dict)
    expected_importer = importer_path(expected_platform).as_posix()
    if importer["path"] != expected_importer:
        raise HandoffError(
            f"{HANDOFF_PATH}: importer path is {importer['path']!r}, "
            f"expected {expected_importer!r}"
        )
    actual_importer_hash = sha256(importer_bytes)
    if importer["sha256"] != actual_importer_hash:
        raise HandoffError(
            f"{HANDOFF_PATH}: importer sha256 does not match installed {expected_importer}"
        )
    expected_runtime = set(importer_runtime_bytes)
    runtime_items = importer["runtime"]
    declared_runtime = {item["path"]: item["sha256"] for item in runtime_items}
    if len(declared_runtime) != len(runtime_items):
        raise HandoffError(f"{HANDOFF_PATH}: importer runtime paths are duplicated")
    if set(declared_runtime) != expected_runtime:
        raise HandoffError(
            f"{HANDOFF_PATH}: importer runtime paths do not match the selected contract"
        )
    for path in sorted(expected_runtime):
        if declared_runtime[path] != sha256(importer_runtime_bytes[path]):
            raise HandoffError(
                f"{HANDOFF_PATH}: importer runtime sha256 does not match installed {path}"
            )


def _verify_capabilities(
    capabilities: dict[str, object],
    capability_bytes: bytes,
    capability_schema_bytes: bytes,
) -> None:
    actual_capability_hash = sha256(capability_bytes)
    if capabilities["sha256"] != actual_capability_hash:
        raise HandoffError(
            f"{HANDOFF_PATH}: capability sha256 does not match installed "
            f"{CAPABILITIES_PATH}"
        )
    capability_document = _json(capability_bytes, str(CAPABILITIES_PATH))
    if capabilities["content"] != capability_document:
        raise HandoffError(
            f"{HANDOFF_PATH}: embedded capability content does not match installed "
            f"{CAPABILITIES_PATH}"
        )
    capability_schema = _json(capability_schema_bytes, str(CAPABILITIES_SCHEMA_PATH))
    _validate(capability_document, capability_schema, str(CAPABILITIES_PATH))


def verify_handoff(
    prefix: Path,
    *,
    expected_sdk_source_sha: str,
    expected_platform: str,
    expected_importer_runtime_paths: set[str] | None,
) -> dict[str, object]:
    importer_bytes: bytes | None = None
    runtime_bytes: dict[str, bytes] | None = None
    if expected_importer_runtime_paths is None:
        _require_no_importer(prefix, expected_platform)
    else:
        importer_bytes = _read_bytes(
            prefix / importer_path(expected_platform), limit=512 * 1024 * 1024
        )
        runtime_bytes = _installed_importer_runtime(
            prefix, expected_importer_runtime_paths
        )
    return verify_payload(
        handoff_bytes=_read_bytes(prefix / HANDOFF_PATH),
        handoff_schema_bytes=_read_bytes(prefix / HANDOFF_SCHEMA_PATH),
        importer_bytes=importer_bytes,
        importer_runtime_bytes=runtime_bytes,
        capability_bytes=_read_bytes(prefix / CAPABILITIES_PATH),
        capability_schema_bytes=_read_bytes(prefix / CAPABILITIES_SCHEMA_PATH),
        expected_sdk_source_sha=expected_sdk_source_sha,
        expected_platform=expected_platform,
    )


def verify_development_identity(
    prefix: Path, *, source_dir: Path, source_sha: str, platform: str
) -> bytes:
    """Validate an immutable local SDK identity without changing release status."""
    import re
    import subprocess

    if re.fullmatch(r"(?:[0-9a-f]{64}|[0-9a-f]{40})", source_sha) is None:
        raise HandoffError("source SHA must be a full lowercase Git commit SHA")
    source_dir = source_dir.resolve(strict=True)

    def git(*arguments: str) -> str:
        result = subprocess.run(
            ["git", "-C", str(source_dir), *arguments], text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        if result.returncode:
            raise HandoffError("cannot verify immutable source snapshot: " + result.stderr.strip())
        return result.stdout.strip()

    if Path(git("rev-parse", "--show-toplevel")).resolve() != source_dir:
        raise HandoffError("source directory must be the immutable checkout root")
    if git("rev-parse", "HEAD") != source_sha:
        raise HandoffError("source snapshot HEAD differs from requested source SHA")
    if git("status", "--porcelain=v1", "--untracked-files=all"):
        raise HandoffError("development handoff requires a clean committed source snapshot")
    provenance_bytes = _read_bytes(prefix / "sdk-provenance.json")
    marker = _json(provenance_bytes, "sdk-provenance.json")
    if not isinstance(marker, dict):
        raise HandoffError("development SDK provenance must be an object")
    if (marker.get("schema") != "pulp.sdk-provenance.v1" or
            marker.get("kind") != "development" or
            marker.get("profile") not in {"forge-dev", "trace"} or
            marker.get("distribution_eligible") is not False or
            marker.get("source_git_dirty") is not False or
            marker.get("build_type") != "Release"):
        raise HandoffError("SDK must retain non-distributable Release development provenance")
    if marker.get("source_git_sha") != source_sha or marker.get("platform") != platform:
        raise HandoffError("development SDK provenance source/platform identity differs")
    if _read_bytes(prefix / "sdk_build_type.txt").decode().strip() != "Release":
        raise HandoffError("installed development SDK is not Release")
    if _read_bytes(prefix / "version.txt").decode().strip() != marker.get("sdk_version"):
        raise HandoffError("installed SDK version differs from development provenance")
    return provenance_bytes


def main(argv: list[str] | None = None) -> int:
    import argparse
    import sys

    parser = argparse.ArgumentParser(description="Stamp or verify a local SDK capability handoff.")
    parser.add_argument("command", choices=("stamp-dev", "verify-dev"))
    parser.add_argument("--prefix", type=Path, required=True)
    parser.add_argument("--source-dir", type=Path, required=True)
    parser.add_argument("--source-sha", required=True)
    parser.add_argument("--platform", required=True)
    args = parser.parse_args(argv)
    try:
        prefix = args.prefix.resolve(strict=True)
        marker = verify_development_identity(
            prefix, source_dir=args.source_dir, source_sha=args.source_sha, platform=args.platform)
        # Imported here because the official-release producer imports this module.
        # Only its runtime-list authority is used; no official marker is emitted.
        from sdk_provenance import importer_runtime_contract
        runtime_paths = importer_runtime_contract(prefix, args.platform)
        if args.command == "stamp-dev":
            document = build_handoff(prefix, sdk_source_sha=args.source_sha,
                                     platform=args.platform,
                                     expected_importer_runtime_paths=runtime_paths)
            write_atomically(prefix / HANDOFF_PATH, document)
        verify_handoff(prefix, expected_sdk_source_sha=args.source_sha,
                       expected_platform=args.platform,
                       expected_importer_runtime_paths=runtime_paths)
        after = verify_development_identity(
            prefix, source_dir=args.source_dir, source_sha=args.source_sha, platform=args.platform)
        if after != marker:
            raise HandoffError("development provenance changed during handoff operation")
        print(f"OK: {args.command} capability handoff; development provenance preserved")
        return 0
    except (RuntimeError, OSError, ValueError) as error:
        print(f"sdk-capability-handoff: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
