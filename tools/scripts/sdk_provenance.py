#!/usr/bin/env python3
"""Create and verify the fail-closed provenance marker for official Pulp SDKs."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from sdk_capability_handoff import (
    HandoffError,
    HANDOFF_PATH,
    build_handoff,
    verify_handoff,
    write_atomically as write_handoff_atomically,
)


SCHEMA = "pulp.sdk-provenance.v1"
PROFILE = "official-release"
# The PULP_PROFILE a release configure is held to; recorded as `build_profile`.
BUILD_PROFILE = "release"
SHA_RE = re.compile(r"(?<![0-9a-f])(?:[0-9a-f]{64}|[0-9a-f]{40})(?![0-9a-f])")
VERSION_RE = re.compile(r"[0-9]+\.[0-9]+\.[0-9]+")
# ARM64EC is a separate Windows ABI; the ordinary ARM64 SDK cannot substitute.
PLATFORM_RE = re.compile(r"(?:(?:darwin|linux|windows)-(?:arm64|x64)|windows-arm64ec)")
INSPECTOR_SDK_FLOOR = (0, 772, 0)
PRODUCT_MATRIX = Path(__file__).with_name("release_product_matrix.json")
BUILD_INFO_PATH = Path("include/pulp/runtime/build_info.hpp")
BUILD_INFO_MAX_BYTES = 64 * 1024
INTEGRITY_SCHEMA = "pulp.sdk-integrity.v1"
INTEGRITY_SDK_FLOOR = (0, 807, 0)
BUILD_INFO_CANONICAL_RE = re.compile(
    r"""\A\s*
    \#pragma[^\S\r\n]+once[^\S\r\n]*\r?\n\s*
    \#include[^\S\r\n]+<string_view>[^\S\r\n]*\r?\n\s*
    namespace\s+pulp::runtime\s*\{\s*
    inline\s+constexpr\s+std::string_view\s+kBuildType\s*=\s*
        "(?P<build_type>[^"\\\r\n]*)"\s*;\s*
    inline\s+constexpr\s+std::string_view\s+kBuildIso8601\s*=\s*
        "(?:\\[^\r\n]|[^"\\\r\n])*"\s*;\s*
    inline\s+constexpr\s+std::string_view\s+kGitSha\s*=\s*
        "(?P<git_sha>[^"\\\r\n]*)"\s*;\s*
    inline\s+constexpr\s+bool\s+kGitDirty\s*=\s*
        (?P<git_dirty>true|false)\s*;\s*
    inline\s+constexpr\s+std::string_view\s+kSdkVersion\s*=\s*
        "(?P<sdk_version>[^"\\\r\n]*)"\s*;\s*
    inline\s+constexpr\s+std::string_view\s+kStampLabel\s*=\s*
        "(?:\\[^\r\n]|[^"\\\r\n])*"\s*;\s*
    \}\s*\Z""",
    re.VERBOSE,
)


class ProvenanceError(RuntimeError):
    pass


PULP_CONFIG_PATH = Path("lib/cmake/Pulp/PulpConfig.cmake")
VELLUM_BUNDLE_ROOT = Path("share/pulp/vellum-sdk")
VELLUM_RECORD_NAME = "pulp-vellum-provenance.json"
VELLUM_RECORD_SCHEMA = "pulp.vellum-sdk-provenance.v1"
HEX64_RE = re.compile(r"[0-9a-f]{64}")
# The one form the install writes the SDK's UI mode in (PulpConfig.cmake.in).
# check_vellum_sdk_staging.py is the strict gate on every other spelling; this
# producer only needs to read the value the release build installed.
UI_MODE_LINE_RE = re.compile(r'set\(PULP_SDK_UI_FROM_VELLUM "([^"]*)"\)')


def installed_ui_from_vellum(prefix: Path) -> bool:
    """Whether the installed PulpConfig.cmake records an SDK whose UI comes from Vellum.

    An SDK from before the flag existed records nothing and has Pulp's own UI.
    """
    config = prefix / PULP_CONFIG_PATH
    if not config.is_file():
        return False
    found = []
    for line in _read_text(config).splitlines():
        match = UI_MODE_LINE_RE.fullmatch(line.split("#", 1)[0].strip())
        if match:
            found.append(match.group(1))
    if len(found) > 1:
        raise ProvenanceError(
            f"{PULP_CONFIG_PATH} records PULP_SDK_UI_FROM_VELLUM {len(found)} times"
        )
    if found and found[0] not in ("ON", "OFF"):
        raise ProvenanceError(
            f"{PULP_CONFIG_PATH} records PULP_SDK_UI_FROM_VELLUM {found[0]!r}, not ON or OFF"
        )
    return bool(found) and found[0] == "ON"


def _pulp_view_pair(platform: str) -> tuple[Path, Path]:
    archive = (
        Path("lib/pulp-view-script.lib")
        if platform.startswith("windows-")
        else Path("lib/libpulp-view-script.a")
    )
    return Path("include/pulp/view/widget_bridge.hpp"), archive


def vellum_record_path(prefix: Path) -> Path:
    """The bundled Vellum's provenance record, relative to the prefix.

    It must be the one record under share/pulp/vellum-sdk, a regular file that
    names a verified pinned release whose tag matches its directory.
    """
    root = prefix / VELLUM_BUNDLE_ROOT
    try:
        versions = sorted(child.name for child in root.iterdir() if child.is_dir())
    except OSError as exc:
        raise ProvenanceError(
            f"an SDK whose UI comes from Vellum must bundle it under {VELLUM_BUNDLE_ROOT}: {exc}"
        ) from exc
    if len(versions) != 1:
        raise ProvenanceError(
            f"{VELLUM_BUNDLE_ROOT} must hold exactly one Vellum SDK, found {versions}"
        )
    version = versions[0]
    relative = VELLUM_BUNDLE_ROOT / version / VELLUM_RECORD_NAME
    path = prefix / relative
    if path.is_symlink() or not path.is_file():
        raise ProvenanceError(f"{relative} is missing or not a regular file")
    try:
        record = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ProvenanceError(f"cannot read {relative}: {exc}") from exc
    if not isinstance(record, dict):
        raise ProvenanceError(f"{relative} is not an object")
    if (
        record.get("schema") != VELLUM_RECORD_SCHEMA
        or record.get("source") != "pinned-release"
        or record.get("verified") is not True
        or record.get("version") != version
        or record.get("tag") != f"v{version}"
        or not HEX64_RE.fullmatch(str(record.get("archive_sha256", "")))
        or not HEX64_RE.fullmatch(str(record.get("manifest_sha256", "")))
    ):
        reason = f" ({record['reason']})" if record.get("reason") else ""
        raise ProvenanceError(
            f"{relative} does not record a verified pinned Vellum release{reason}"
        )
    return relative


def _coherence_paths(
    prefix: Path, platform: str, ui_from_vellum: bool
) -> tuple[Path, Path]:
    """The two files an official SDK binds so a consumer cannot mix SDKs.

    With Pulp's own UI they are WidgetBridge's header and the pulp-view-script
    archive that implements it. An SDK whose UI comes from Vellum ships
    neither; it binds the bundled Vellum's verified provenance record and the
    PulpConfig.cmake that records the mode.
    """
    if not ui_from_vellum:
        return _pulp_view_pair(platform)
    shipped = [
        path.as_posix() for path in _pulp_view_pair(platform) if (prefix / path).exists()
    ]
    if shipped:
        raise ProvenanceError(
            "an SDK whose UI comes from Vellum must not ship Pulp's own view "
            f"({', '.join(shipped)})"
        )
    return vellum_record_path(prefix), PULP_CONFIG_PATH


def _sha256(path: Path) -> str:
    try:
        digest = hashlib.sha256()
        with path.open("rb") as handle:
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                digest.update(chunk)
        return digest.hexdigest()
    except OSError as exc:
        raise ProvenanceError(f"cannot hash SDK coherence member {path}: {exc}") from exc


def build_integrity(
    prefix: Path, platform: str, ui_from_vellum: bool = False
) -> dict[str, object]:
    files = {
        path.as_posix(): _sha256(prefix / path)
        for path in _coherence_paths(prefix, platform, ui_from_vellum)
    }
    return {"schema": INTEGRITY_SCHEMA, "algorithm": "sha256", "files": files}


def verify_integrity(
    prefix: Path, platform: str, value: object, ui_from_vellum: bool = False
) -> None:
    expected = build_integrity(prefix, platform, ui_from_vellum)
    if value != expected:
        pair = (
            "the bundled Vellum's provenance record and PulpConfig.cmake"
            if ui_from_vellum
            else "widget_bridge.hpp and pulp-view-script"
        )
        raise ProvenanceError(
            f"SDK coherence integrity mismatch: {pair} must come from the same stamped SDK"
        )


def _reject_repeated_keys(pairs: list[tuple[str, object]]) -> dict[str, object]:
    """json.loads keeps the last repeated key, so an ambiguous lock must be refused."""
    seen: set[str] = set()
    for key, _ in pairs:
        if key in seen:
            raise ValueError(f"repeated JSON key {key!r}")
        seen.add(key)
    return dict(pairs)


def _verify_vellum_against_lock(prefix: Path, source_dir: Path, platform: str) -> None:
    """The bundled Vellum must be the release this source's pulp.lock pins."""
    try:
        lock = json.loads(
            _read_text(source_dir / "pulp.lock"),
            object_pairs_hook=_reject_repeated_keys,
        )
        vellum = lock["vellum"]
        tag = vellum["tag"]
        if lock["schema"] == "pulp.lock.v2":
            sdk = vellum["sdk"][platform]
            digest, manifest = sdk["digest"], sdk["manifest_digest"]
        elif lock["schema"] == "pulp.lock.v1" and platform == "darwin-arm64":
            # The release workflow can run this helper on an older source tag.
            digest, manifest = vellum["sdk_digest"], vellum["sdk_manifest_digest"]
        else:
            raise ValueError(f"no supported Vellum lock schema for {platform}")
    except (KeyError, TypeError, ValueError) as exc:
        raise ProvenanceError(f"cannot read the pinned Vellum from pulp.lock: {exc}") from exc
    relative = vellum_record_path(prefix)
    record = json.loads((prefix / relative).read_text(encoding="utf-8"))
    if (
        record.get("tag") != tag
        or record.get("archive_sha256") != digest
        or record.get("manifest_sha256") != manifest
    ):
        raise ProvenanceError(
            f"{relative} records Vellum {record.get('tag')!r}, not pulp.lock's pinned {tag}"
        )


def importer_runtime_contract(prefix: Path, platform: str) -> set[str] | None:
    """The importer runtime the capability handoff binds, or None when there is none.

    An SDK whose UI comes from Vellum ships no Pulp design importer.
    """
    if installed_ui_from_vellum(prefix):
        return None
    return _importer_runtime_paths(prefix, platform)


def _version_tuple(value: str) -> tuple[int, int, int]:
    if not VERSION_RE.fullmatch(value):
        raise ProvenanceError(f"invalid SDK version: {value!r}")
    return tuple(int(part) for part in value.split("."))  # type: ignore[return-value]


def _load_product_matrix() -> dict[str, object]:
    """Read release_product_matrix.json, refusing a repeated key (json keeps the last)."""
    matrix = json.loads(
        PRODUCT_MATRIX.read_text(encoding="utf-8"),
        object_pairs_hook=_reject_repeated_keys,
    )
    if not isinstance(matrix, dict):
        raise TypeError("product matrix must be a JSON object")
    return matrix


def _capability_handoff_required(prefix: Path) -> bool:
    try:
        matrix = _load_product_matrix()
        floor = str(matrix["capability_handoff_floor"])
    except (KeyError, TypeError, OSError, ValueError) as exc:
        raise ProvenanceError(
            f"cannot determine capability handoff floor from {PRODUCT_MATRIX}: {exc}"
        ) from exc
    return _version_tuple(_read_text(prefix / "version.txt")) >= _version_tuple(floor)


def _importer_runtime_paths(prefix: Path, platform: str) -> set[str]:
    try:
        matrix = _load_product_matrix()
        members = matrix["common_cli_members"]
        node_floor = str(matrix.get("node_runtime_floor", "999999.0.0"))
        illustrator_floor = str(
            matrix.get("illustrator_import_floor", "999999.0.0")
        )
        materialized_contract_floor = str(
            matrix.get("materialized_binding_contract_floor", "999999.0.0")
        )
    except (KeyError, TypeError, OSError, ValueError) as exc:
        raise ProvenanceError(
            f"cannot determine importer runtime contract from {PRODUCT_MATRIX}: {exc}"
        ) from exc
    capture_prefix = "browser_capture/"
    paths = {
        "bin/browser_capture-v1/" + str(member).removeprefix(capture_prefix)
        for member in members
        if isinstance(member, str) and member.startswith(capture_prefix)
    }
    version = _version_tuple(_read_text(prefix / "version.txt"))
    if version >= _version_tuple(materialized_contract_floor):
        # These sibling modules are installed with the binding contract but are
        # intentionally kept out of common_cli_members because that matrix
        # describes the browser runtime archive. Keep the handoff's exact tree
        # contract explicit so a complete SDK cannot be rejected as stale.
        paths.update({
            "bin/jsx-runtime/materialized_binding_contract.mjs",
            "bin/jsx-runtime/materialized_source_emitter.mjs",
            "bin/jsx-runtime/materialized_ids_map.mjs",
        })
    if version >= _version_tuple(illustrator_floor):
        paths.add("bin/import-design/illustrator_to_svg.py")
    if not paths:
        raise ProvenanceError(f"empty importer runtime contract in {PRODUCT_MATRIX}")
    if version >= _version_tuple(node_floor):
        node_name = "node.exe" if platform.startswith("windows-") else "node"
        paths.update({
            f"bin/browser_capture-v1/{node_name}",
            "bin/browser_capture-v1/node.LICENSE",
        })
    return paths


def _read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8").strip()
    except OSError as exc:
        raise ProvenanceError(f"cannot read {path}: {exc}") from exc


def _read_bounded_text(path: Path, *, limit: int) -> str:
    try:
        with path.open("rb") as handle:
            data = handle.read(limit + 1)
    except OSError as exc:
        raise ProvenanceError(f"cannot read {path}: {exc}") from exc
    if len(data) > limit:
        raise ProvenanceError(f"{path} exceeds the {limit}-byte limit")
    try:
        return data.decode("utf-8").strip()
    except UnicodeDecodeError as exc:
        raise ProvenanceError(f"{path} is not valid UTF-8: {exc}") from exc


def _strip_cpp_comments(text: str) -> str:
    if re.search(r"\\\r?\n", text):
        raise ProvenanceError(
            "installed build_info.hpp contains unsupported C++ line splicing"
        )
    output: list[str] = []
    index = 0
    state = "code"
    while index < len(text):
        char = text[index]
        following = text[index + 1] if index + 1 < len(text) else ""
        if state == "code":
            if char == "/" and following == "/":
                output.extend("  ")
                index += 2
                state = "line-comment"
                continue
            if char == "/" and following == "*":
                output.extend("  ")
                index += 2
                state = "block-comment"
                continue
            output.append(char)
            if char == '"':
                state = "string"
            elif char == "'":
                state = "character"
            index += 1
            continue
        if state == "line-comment":
            output.append("\n" if char == "\n" else " ")
            index += 1
            if char == "\n":
                state = "code"
            continue
        if state == "block-comment":
            if char == "*" and following == "/":
                output.extend("  ")
                index += 2
                state = "code"
            else:
                output.append("\n" if char == "\n" else " ")
                index += 1
            continue
        output.append(char)
        index += 1
        if char == "\\" and index < len(text):
            output.append(text[index])
            index += 1
        elif (state == "string" and char == '"') or (
            state == "character" and char == "'"
        ):
            state = "code"
    if state in {"block-comment", "string", "character"}:
        raise ProvenanceError("installed build_info.hpp has unterminated C++ syntax")
    return "".join(output)


def parse_build_info(text: str) -> dict[str, str | bool]:
    text = _strip_cpp_comments(text)
    if 'R"' in text:
        raise ProvenanceError(
            "installed build_info.hpp contains unsupported C++ raw strings"
        )
    if "%:" in text:
        raise ProvenanceError(
            "installed build_info.hpp contains unsupported preprocessing digraphs"
        )
    match = BUILD_INFO_CANONICAL_RE.fullmatch(text)
    if match is None:
        raise ProvenanceError(
            "installed build_info.hpp does not match the canonical generated structure"
        )
    return {
        "kBuildType": match.group("build_type"),
        "kGitSha": match.group("git_sha"),
        "kGitDirty": match.group("git_dirty") == "true",
        "kSdkVersion": match.group("sdk_version"),
    }


def verify_build_info_text(
    text: str, *, expected_version: str, expected_source_sha: str
) -> dict[str, str | bool]:
    build_info = parse_build_info(text)
    if build_info["kBuildType"] != "Release":
        raise ProvenanceError(
            "installed build_info.hpp is not a Release build "
            f"(kBuildType={build_info['kBuildType']!r})"
        )
    if build_info["kGitDirty"] is not False:
        raise ProvenanceError("installed build_info.hpp reports tracked source changes")
    if build_info["kSdkVersion"] != expected_version:
        raise ProvenanceError(
            "installed build_info.hpp SDK version does not match provenance "
            f"({build_info['kSdkVersion']!r} != {expected_version!r})"
        )
    short_sha = build_info["kGitSha"]
    if (
        not isinstance(short_sha, str)
        or (re.fullmatch(r"[0-9a-f]{7,39}", short_sha) is None
            and short_sha != expected_source_sha)
        or not expected_source_sha.startswith(short_sha)
    ):
        raise ProvenanceError(
            "installed build_info.hpp source SHA does not match provenance "
            f"({short_sha!r} is not a prefix of {expected_source_sha!r})"
        )
    return build_info


def verify_installed_build_info(
    prefix: Path, *, expected_version: str, expected_source_sha: str
) -> dict[str, str | bool]:
    return verify_build_info_text(
        _read_bounded_text(
            prefix / BUILD_INFO_PATH,
            limit=BUILD_INFO_MAX_BYTES,
        ),
        expected_version=expected_version,
        expected_source_sha=expected_source_sha,
    )


def _cache_bool(build_dir: Path, name: str) -> bool:
    cache = _read_text(build_dir / "CMakeCache.txt")
    match = re.search(rf"(?m)^{re.escape(name)}:(?:BOOL|INTERNAL)=(.+)$", cache)
    if not match:
        raise ProvenanceError(f"{name} is missing from {build_dir / 'CMakeCache.txt'}")
    value = match.group(1).strip().upper()
    if value not in {"ON", "OFF", "TRUE", "FALSE"}:
        raise ProvenanceError(f"{name} has non-boolean cache value {value!r}")
    return value in {"ON", "TRUE"}


def _cache_bool_or(build_dir: Path, name: str, default: bool) -> bool:
    """Like _cache_bool, but an absent key reads as `default`."""
    cache = _read_text(build_dir / "CMakeCache.txt")
    if not re.search(rf"(?m)^{re.escape(name)}:(?:BOOL|INTERNAL)=", cache):
        return default
    return _cache_bool(build_dir, name)


def _cache_string(build_dir: Path, name: str) -> str:
    cache = _read_text(build_dir / "CMakeCache.txt")
    match = re.search(
        rf"(?m)^{re.escape(name)}:(?:STRING|INTERNAL|UNINITIALIZED)=(.*)$", cache
    )
    if not match:
        raise ProvenanceError(f"{name} is missing from {build_dir / 'CMakeCache.txt'}")
    return match.group(1).strip()


# Optional for historical SDKs. When present, bind producer capabilities to the
# installed config/archive rather than trusting consumer CMake cache switches.
GPU_AUDIO_CAPABILITIES = {
    "shared_provider": ("PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO", "PULP_GPU_AUDIO_HAS_DAWN_SHARED_IO"),
    "shared_convolver": ("PULP_GPU_AUDIO_ENABLE_EXPERIMENTAL_SHARED_IO_CONVOLVER", "PULP_GPU_AUDIO_SHARED_CONVOLVER_ENABLED"),
    "exact_provider_proof": ("PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF", "PULP_GPU_AUDIO_EXACT_PROVIDER_PROOF_ENABLED"),
}


def _installed_gpu_audio_capability_schema(prefix: Path) -> bool:
    config = prefix / "lib/cmake/Pulp/PulpConfig.cmake"
    if not config.exists():
        return False
    text = _read_text(config)
    if "PULP_GPU_AUDIO_CAPABILITY_SCHEMA" not in text:
        return False
    matches = re.findall(r'set\(\s*PULP_GPU_AUDIO_CAPABILITY_SCHEMA\s+"([^"\n]+)"\s*\)', text)
    if matches != ["1"]:
        raise ProvenanceError("unsupported installed GPU-audio capability schema")
    return True


def _gpu_audio_capability_receipt(prefix: Path, platform: str,
                                  capabilities: dict[str, bool]) -> dict[str, object]:
    if set(capabilities) != set(GPU_AUDIO_CAPABILITIES) or any(
        type(value) is not bool for value in capabilities.values()
    ):
        raise ProvenanceError("invalid GPU-audio capability facts")
    # Two providers can authenticate the shared convolver: Pulp's own Dawn, by
    # the exact proof, or the Dawn the bundled Vellum owns. core/gpu_audio's
    # CMakeLists.txt accepts the same two. The callers bind the installed UI mode
    # to the producer's cache and to a verified pinned Vellum release.
    authenticated = capabilities["exact_provider_proof"] or (
        platform == "darwin-arm64" and installed_ui_from_vellum(prefix)
    )
    if capabilities["shared_convolver"] and not (
        capabilities["shared_provider"] and authenticated
    ):
        raise ProvenanceError("shared convolver requires an authenticated shared provider")
    if capabilities["exact_provider_proof"] and (
        platform != "darwin-arm64" or not capabilities["shared_provider"]
    ):
        raise ProvenanceError("exact GPU-audio provider proof requires darwin-arm64 shared provider")
    if not _installed_gpu_audio_capability_schema(prefix):
        raise ProvenanceError("missing installed GPU-audio capability schema")
    config = Path("lib/cmake/Pulp/PulpConfig.cmake")
    text = _read_text(prefix / config)
    for key, (_, exported) in GPU_AUDIO_CAPABILITIES.items():
        matches = re.findall(r'set\(\s*' + exported + r'\s+"(ON|OFF|TRUE|FALSE)"\s*\)', text)
        if len(matches) != 1 or (matches[0] in {"ON", "TRUE"}) != capabilities[key]:
            raise ProvenanceError(f"installed SDK capability mismatch: {exported}")
    archive = Path("lib/pulp-gpu-audio.lib" if platform.startswith("windows-")
                   else "lib/libpulp-gpu-audio.a")
    return {"schema": "pulp.sdk-gpu-audio-capabilities.v1",
            "capabilities": capabilities,
            "files": {p.as_posix(): _sha256(prefix / p) for p in (config, archive)}}


def _build_gpu_audio_capability_receipt(prefix: Path, build_dir: Path,
                                        platform: str) -> dict[str, object] | None:
    # Compatibility helpers also stamp old tags. Absent schema means unknown,
    # even if an older producer already knew some of these individual flags.
    cache = _read_text(build_dir / "CMakeCache.txt")
    schema = re.search(r"(?m)^PULP_GPU_AUDIO_CAPABILITY_SCHEMA:INTERNAL=(.+)$", cache)
    if not schema:
        if _installed_gpu_audio_capability_schema(prefix):
            raise ProvenanceError("missing GPU-audio producer capability schema")
        return None
    if schema.group(1).strip() != "1":
        raise ProvenanceError("unsupported GPU-audio producer capability schema")
    capabilities = {key: _cache_bool(build_dir, name)
                    for key, (name, _) in GPU_AUDIO_CAPABILITIES.items()}
    return _gpu_audio_capability_receipt(prefix, platform, capabilities)


def _git(repo: Path, *args: str) -> str:
    completed = subprocess.run(
        ["git", "-C", str(repo), *args],
        check=False,
        capture_output=True,
        text=True,
    )
    if completed.returncode:
        detail = completed.stderr.strip() or completed.stdout.strip()
        raise ProvenanceError(f"git {' '.join(args)} failed: {detail}")
    return completed.stdout.strip()


def build_release_marker(
    *,
    prefix: Path,
    build_dir: Path,
    source_dir: Path,
    release_tag: str,
    source_sha: str,
    platform: str,
) -> dict[str, object]:
    if not PLATFORM_RE.fullmatch(platform):
        raise ProvenanceError(f"unsupported SDK platform: {platform!r}")
    version = _read_text(prefix / "version.txt")
    build_type = _read_text(prefix / "sdk_build_type.txt")
    if not VERSION_RE.fullmatch(version):
        raise ProvenanceError(f"installed SDK version is invalid: {version!r}")
    if release_tag != f"v{version}":
        raise ProvenanceError(
            f"release tag {release_tag!r} does not match installed SDK version {version!r}"
        )
    if build_type != "Release":
        raise ProvenanceError(
            f"installed SDK build type is {build_type!r}, expected 'Release'"
        )
    if not SHA_RE.fullmatch(source_sha):
        raise ProvenanceError(f"source SHA must be 40 or 64 lowercase hex characters: {source_sha!r}")

    head = _git(source_dir, "rev-parse", "HEAD")
    tagged = _git(source_dir, "rev-parse", f"{release_tag}^{{commit}}")
    if head != source_sha or tagged != source_sha:
        raise ProvenanceError(
            "official provenance requires HEAD, the release tag, and source SHA "
            f"to identify one commit (HEAD={head}, tag={tagged}, requested={source_sha})"
        )
    dirty = _git(
        source_dir,
        "status",
        "--porcelain",
        "--untracked-files=no",
        "--ignore-submodules=untracked",
    )
    if dirty:
        raise ProvenanceError(
            "official provenance requires a clean tracked source tree; "
            f"git status reported: {dirty!r}"
        )

    audio_probes = _cache_bool(build_dir, "PULP_ENABLE_AUDIO_PROBES")
    inspector = _cache_bool(build_dir, "PULP_ENABLE_INSPECTOR")
    expected_inspector = _version_tuple(version) >= INSPECTOR_SDK_FLOOR
    if audio_probes or inspector != expected_inspector:
        raise ProvenanceError(
            "official release SDK feature contract requires "
            f"audio_probes=OFF and inspector={'ON' if expected_inspector else 'OFF'}"
        )
    # A traced build links Perfetto and carries the retained ship sentinel, so it
    # is a development artifact by construction. `pulp ship` already refuses one,
    # but an official SDK must not be able to reach that point at all: refuse to
    # mint release provenance for a build that had tracing on.
    if _cache_bool(build_dir, "PULP_TRACING"):
        raise ProvenanceError(
            "official release SDK feature contract requires tracing=OFF; this "
            "build was configured with PULP_TRACING=ON and is development-only"
        )
    # The shell exec/execAsync JS bridge hands a scripted UI a /bin/sh. The
    # release lanes configure with PULP_DEV_BRIDGE_EXEC=OFF; a missing key means
    # a source tree that compiled it in unconditionally, and _cache_bool
    # already refuses that.
    if _cache_bool(build_dir, "PULP_DEV_BRIDGE_EXEC"):
        raise ProvenanceError(
            "official release SDK feature contract requires bridge_exec=OFF; this "
            "build was configured with PULP_DEV_BRIDGE_EXEC=ON and is development-only"
        )
    # PULP_PROFILE=release is the one authoritative statement of the shipped
    # option set (tools/cmake/PulpProfiles.cmake); the per-option checks above
    # stay as independent evidence. A cache without the key predates the
    # profile and _cache_string refuses it, so an old tag cannot be re-minted.
    build_profile = _cache_string(build_dir, "PULP_PROFILE")
    if build_profile != BUILD_PROFILE:
        raise ProvenanceError(
            f"official release SDK requires PULP_PROFILE={BUILD_PROFILE}; this build "
            f"was configured with PULP_PROFILE={build_profile!r} and is development-only"
        )
    # PULP_PROFILE_ALLOW_OVERRIDE leaves PULP_PROFILE=release in the cache but
    # publishes PULP_PROFILE_OVERRIDDEN=ON; such a build kept an enforced
    # option on and is a dev build whatever the profile key says.
    if _cache_bool_or(build_dir, "PULP_PROFILE_OVERRIDDEN", False):
        raise ProvenanceError(
            "official release SDK requires an unoverridden release profile; this "
            "build was configured with PULP_PROFILE_ALLOW_OVERRIDE and is development-only"
        )
    has_vellum_d15 = _cache_bool(build_dir, "PULP_GPU_AUDIO_HAS_VELLUM_D15")
    vellum_d15_release_eligible = _cache_bool(
        build_dir, "PULP_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE"
    )
    if has_vellum_d15:
        detail = (
            "development-only"
            if not vellum_d15_release_eligible
            else "not yet supported by the production archive contract"
        )
        raise ProvenanceError(
            "official release SDK feature contract forbids the Vellum D15 "
            f"GPU-audio provider ({detail})"
        )

    ui_from_vellum = _cache_bool_or(build_dir, "PULP_UI_FROM_VELLUM_IN_TREE", False)
    installed_mode = installed_ui_from_vellum(prefix)
    if installed_mode != ui_from_vellum:
        raise ProvenanceError(
            "the build configured PULP_UI_FROM_VELLUM_IN_TREE="
            f"{'ON' if ui_from_vellum else 'OFF'}, but the installed {PULP_CONFIG_PATH} "
            f"records PULP_SDK_UI_FROM_VELLUM {'ON' if installed_mode else 'OFF'}"
        )
    if ui_from_vellum:
        _verify_vellum_against_lock(prefix, source_dir, platform)

    marker = {
        "schema": SCHEMA,
        "kind": "release",
        "profile": PROFILE,
        "build_profile": BUILD_PROFILE,
        "distribution_eligible": True,
        "sdk_version": version,
        "source_git_ref": release_tag,
        "source_git_sha": source_sha,
        "source_git_dirty": False,
        "platform": platform,
        "build_type": build_type,
        "features": {
            "audio_probes": False,
            "bridge_exec": False,
            "inspector": expected_inspector,
            "tracing": False,
        },
        "ui_from_vellum": ui_from_vellum,
    }
    gpu_audio = _build_gpu_audio_capability_receipt(prefix, build_dir, platform)
    if gpu_audio is not None:
        marker["gpu_audio"] = gpu_audio
    if _version_tuple(version) >= INTEGRITY_SDK_FLOOR:
        marker["integrity"] = build_integrity(prefix, platform, ui_from_vellum)
    verify_installed_build_info(
        prefix,
        expected_version=version,
        expected_source_sha=source_sha,
    )
    return marker


def write_atomically(path: Path, marker: dict[str, object]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = json.dumps(marker, indent=2, sort_keys=True) + "\n"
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


def verify_release_marker(
    prefix: Path, *, expected_platform: str, expected_source_sha: str
) -> dict[str, object]:
    path = prefix / "sdk-provenance.json"
    try:
        marker = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise ProvenanceError(f"cannot read valid provenance marker {path}: {exc}") from exc
    expected = {
        "schema": SCHEMA,
        "kind": "release",
        "profile": PROFILE,
        "distribution_eligible": True,
        "source_git_dirty": False,
        "build_type": "Release",
    }
    for key, value in expected.items():
        if marker.get(key) != value:
            raise ProvenanceError(f"{path}: {key} is {marker.get(key)!r}, expected {value!r}")
    version = marker.get("sdk_version")
    source_sha = marker.get("source_git_sha")
    if not isinstance(version, str) or not VERSION_RE.fullmatch(version):
        raise ProvenanceError(f"{path}: sdk_version is invalid")
    if marker.get("source_git_ref") != f"v{version}":
        raise ProvenanceError(f"{path}: source_git_ref does not match sdk_version")
    if not isinstance(source_sha, str) or not SHA_RE.fullmatch(source_sha):
        raise ProvenanceError(f"{path}: source_git_sha is invalid")
    if source_sha != expected_source_sha:
        raise ProvenanceError(
            f"{path}: source_git_sha is {source_sha!r}, expected {expected_source_sha!r}"
        )
    if not PLATFORM_RE.fullmatch(expected_platform):
        raise ProvenanceError(f"expected platform is invalid: {expected_platform!r}")
    if marker.get("platform") != expected_platform:
        raise ProvenanceError(
            f"{path}: platform is {marker.get('platform')!r}, expected {expected_platform!r}"
        )
    expected_features = {
        "audio_probes": False,
        "inspector": _version_tuple(version) >= INSPECTOR_SDK_FLOOR,
    }
    features = marker.get("features")
    # `tracing` is newer than the oldest markers in the wild, so its absence is
    # not a failure: SDKs minted before it existed were built by a pipeline that
    # never enabled tracing. Its presence, however, is binding — a release
    # marker may not claim a traced build.
    if isinstance(features, dict) and "tracing" in features:
        expected_features["tracing"] = False
    # Same rule for `bridge_exec`: markers minted before the key existed came
    # from a pipeline that could not record it, but a present key may only
    # ever say the shell bridge is absent.
    if isinstance(features, dict) and "bridge_exec" in features:
        expected_features["bridge_exec"] = False
    if features != expected_features:
        raise ProvenanceError(f"{path}: release feature contract is unsafe")
    # `build_profile` is newer than bridge_exec. Absent on older markers; when
    # present it must name the release profile, because only a
    # PULP_PROFILE=release configure can mint one.
    if "build_profile" in marker and marker["build_profile"] != BUILD_PROFILE:
        raise ProvenanceError(
            f"{path}: build_profile is {marker['build_profile']!r}, expected {BUILD_PROFILE!r}"
        )
    if _installed_gpu_audio_capability_schema(prefix) and "gpu_audio" not in marker:
        raise ProvenanceError("missing GPU-audio capability receipt")
    if "gpu_audio" in marker:
        gpu_audio = marker["gpu_audio"]
        if not isinstance(gpu_audio, dict) or not isinstance(gpu_audio.get("capabilities"), dict):
            raise ProvenanceError("invalid GPU-audio capability receipt")
        if gpu_audio != _gpu_audio_capability_receipt(
            prefix, expected_platform, gpu_audio["capabilities"]
        ):
            raise ProvenanceError("GPU-audio capability integrity mismatch")
    # `ui_from_vellum` is newer than the integrity contract: a marker without it
    # was minted for an SDK with Pulp's own UI. Either way it must agree with
    # the mode the installed PulpConfig.cmake records.
    claimed_ui = marker.get("ui_from_vellum", False)
    if not isinstance(claimed_ui, bool):
        raise ProvenanceError(f"{path}: ui_from_vellum is not a boolean")
    installed_ui = installed_ui_from_vellum(prefix)
    if claimed_ui != installed_ui:
        claimed = "comes from Vellum" if claimed_ui else "is Pulp's own"
        raise ProvenanceError(
            f"{path}: the marker records an SDK whose UI {claimed}, but "
            f"{PULP_CONFIG_PATH} records PULP_SDK_UI_FROM_VELLUM "
            f"{'ON' if installed_ui else 'OFF'}"
        )
    if _version_tuple(version) >= INTEGRITY_SDK_FLOOR:
        verify_integrity(
            prefix, expected_platform, marker.get("integrity"), installed_ui
        )
    if _read_text(prefix / "version.txt") != version:
        raise ProvenanceError(f"{path}: marker version does not match selected SDK prefix")
    if _read_text(prefix / "sdk_build_type.txt") != "Release":
        raise ProvenanceError(f"{path}: selected SDK prefix is not Release")
    verify_installed_build_info(
        prefix,
        expected_version=version,
        expected_source_sha=source_sha,
    )
    return marker


def verify_release_sdk(
    prefix: Path, *, expected_platform: str, expected_source_sha: str
) -> dict[str, object]:
    """Verify the complete release contract for one selected SDK prefix."""
    marker = verify_release_marker(
        prefix,
        expected_platform=expected_platform,
        expected_source_sha=expected_source_sha,
    )
    if _capability_handoff_required(prefix):
        verify_handoff(
            prefix,
            expected_platform=expected_platform,
            expected_sdk_source_sha=expected_source_sha,
            expected_importer_runtime_paths=importer_runtime_contract(
                prefix, expected_platform
            ),
        )
    return marker


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)
    stamp = subparsers.add_parser("stamp")
    stamp.add_argument("--prefix", type=Path, required=True)
    stamp.add_argument("--build-dir", type=Path, required=True)
    stamp.add_argument("--source-dir", type=Path, required=True)
    stamp.add_argument("--release-tag", required=True)
    stamp.add_argument("--source-sha", required=True)
    stamp.add_argument("--platform", required=True)
    verify = subparsers.add_parser("verify")
    verify.add_argument("--prefix", type=Path, required=True)
    verify.add_argument("--platform", required=True)
    verify.add_argument("--source-sha", required=True)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        if args.command == "stamp":
            marker = build_release_marker(
                prefix=args.prefix,
                build_dir=args.build_dir,
                source_dir=args.source_dir,
                release_tag=args.release_tag,
                source_sha=args.source_sha,
                platform=args.platform,
            )
            handoff = None
            if _capability_handoff_required(args.prefix):
                runtime_paths = importer_runtime_contract(
                    args.prefix, args.platform
                )
                handoff = build_handoff(
                    args.prefix,
                    sdk_source_sha=args.source_sha,
                    platform=args.platform,
                    expected_importer_runtime_paths=runtime_paths,
                )
            write_atomically(args.prefix / "sdk-provenance.json", marker)
            if handoff is not None:
                write_handoff_atomically(args.prefix / HANDOFF_PATH, handoff)
            verify_release_sdk(
                args.prefix,
                expected_platform=args.platform,
                expected_source_sha=args.source_sha,
            )
            suffix = " and capability handoff" if handoff is not None else ""
            print(f"OK: stamped official SDK provenance{suffix} in {args.prefix}")
        else:
            verify_release_sdk(
                args.prefix,
                expected_platform=args.platform,
                expected_source_sha=args.source_sha,
            )
            required = _capability_handoff_required(args.prefix)
            suffix = " and capability handoff" if required else ""
            print(f"OK: verified official SDK provenance{suffix} in {args.prefix}")
    except (ProvenanceError, HandoffError, OSError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
