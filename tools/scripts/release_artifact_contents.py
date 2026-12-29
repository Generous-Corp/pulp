#!/usr/bin/env python3
"""Verify the contents of Pulp release archives against the product matrix.

The outer release-asset check proves that files with the expected names exist.
This verifier proves that those files contain the products users are entitled to
receive.  It deliberately runs twice in release-cli.yml: once on each native
build runner (where macOS can perform a real code-signature verification), and
again on the assets downloaded from the GitHub release draft immediately before
publication.
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import importlib.util
import json
import os
import posixpath
import re
import struct
import subprocess
import sys
import tarfile
import tempfile
import unicodedata
import zlib
import zipfile
from contextlib import ExitStack, nullcontext
from dataclasses import dataclass, field
from pathlib import Path, PurePosixPath
from typing import BinaryIO

from sdk_capability_handoff import (
    CAPABILITIES_PATH,
    CAPABILITIES_SCHEMA_PATH,
    HANDOFF_PATH,
    HANDOFF_SCHEMA_PATH,
    HandoffError,
    importer_path,
    verify_payload as verify_capability_handoff_payload,
)
from sdk_provenance import ProvenanceError, verify_build_info_text


DEFAULT_MATRIX_PATH = Path(__file__).with_name("release_product_matrix.json")
GPU_RECIPE_CATALOG_MEMBERS = (
    "pulp-sdk/share/pulp/gpu-recipes.yaml",
    "pulp-sdk/share/pulp/gpu-recipes.schema.json",
)
LEGACY_CLI_BINARY_STEMS = frozenset({"pulp", "pulp-cpp", "pulp-mcp"})
SDK_LICENSE_TEXTS_FLOOR = "1.312.0"
IMPORT_DESIGN_CLI_FLOOR = "0.764.0"
PRE_DECLARATIVE_IMPORT_DESIGN_CLI_BINARY_STEMS = LEGACY_CLI_BINARY_STEMS | {
    "pulp-import-design"
}
PRE_DECLARATIVE_IMPORT_DESIGN_COMMON_CLI_MEMBERS = frozenset(
    {
        "browser_capture/browser_process.mjs",
        "browser_capture/capture.mjs",
        "browser_capture/health.mjs",
        "browser_capture/lifecycle.mjs",
        "browser_capture/network_dependencies.mjs",
        "browser_capture/renderers.mjs",
        "browser_capture/security.mjs",
        "browser_capture/semantics.mjs",
        "browser_capture/settle.mjs",
        "browser_capture/tokens.mjs",
    }
)
MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER = (
    "jsx-runtime/materialized_binding_contract.mjs"
)
MATERIALIZED_SOURCE_EMITTER_CLI_MEMBER = "jsx-runtime/materialized_source_emitter.mjs"
MATERIALIZED_IDS_MAP_CLI_MEMBER = "jsx-runtime/materialized_ids_map.mjs"
MATERIALIZED_RUNTIME_SIBLING_CLI_MEMBERS = frozenset(
    {MATERIALIZED_SOURCE_EMITTER_CLI_MEMBER, MATERIALIZED_IDS_MAP_CLI_MEMBER}
)
CONTROL_BROKER_CLI_MEMBER = "pulp-control-broker"
CONTROL_BROKER_SDK_MEMBER = "pulp-sdk/libexec/pulp/pulp-control-broker"
CONTROL_STANDALONE_HOST_CLI_MEMBER = "pulp-control-standalone-host"
CONTROL_STANDALONE_HOST_CLI_MANIFEST = (
    "pulp-control-standalone-host.inspector-capabilities.json"
)
CONTROL_STANDALONE_HOST_SDK_MEMBER = (
    "pulp-sdk/libexec/pulp/pulp-control-standalone-host"
)
CONTROL_STANDALONE_HOST_SDK_MANIFEST = (
    "pulp-sdk/libexec/pulp/pulp-control-standalone-host.inspector-capabilities.json"
)
VELLUM_D15_DEVELOPMENT_RUNTIME_MEMBER = "pulp-sdk/lib/libvellum-gpu.dylib"
CONTROL_MANIFEST_PERMISSION_TERMS = (
    "implemented",
    "built",
    "host_available",
    "activated",
    "policy_eligible",
    "client_granted",
    "session_live",
)
# CMake owns this set, not this file. CMakeLists.txt seeds
# _pulp_control_standalone_capabilities with the operations every build declares,
# then appends the GPU health probe only when the host's control runtime holds
# the full Standalone composition (macOS with the GPU on, outside the in-tree
# Vellum UI mode). Both configurations ship, so any single hardcoded list is
# wrong for one of them.
# Keep the split here identical to the split there; the capability-contract tests
# parse that CMake block and fail if the two declarations drift apart.
CONTROL_STANDALONE_HOST_BASE_CAPABILITIES = (
    "dev.pulp.instance/read@1",
    "dev.pulp.state/read@1",
)
CONTROL_STANDALONE_HOST_GPU_CAPABILITIES = ("dev.pulp.gpu/health.read@1",)
# Declared when the host's control runtime holds the contract composition (an
# SDK whose UI comes from Vellum).
CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES = (
    "dev.pulp.session/control@1",
    "dev.pulp.state/parameter-gesture@1",
)
# The host emits its capabilities sorted, so each accepted configuration is
# pinned sorted and a reordering reads as a mismatch rather than passing.
CONTROL_STANDALONE_HOST_CAPABILITY_SETS = (
    tuple(sorted(CONTROL_STANDALONE_HOST_BASE_CAPABILITIES)),
    tuple(
        sorted(
            CONTROL_STANDALONE_HOST_BASE_CAPABILITIES
            + CONTROL_STANDALONE_HOST_GPU_CAPABILITIES
        )
    ),
    tuple(
        sorted(
            CONTROL_STANDALONE_HOST_BASE_CAPABILITIES
            + CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES
        )
    ),
)
# The binary marker the broker requires for each capability a Standalone host
# may declare: PULP_INSPECT_CAPABILITY_<adapter id>_V1, with the adapter id from
# capability_definitions.inc (the test checks this table against it). Written
# out because a backfill run copies this verifier without the source tree.
CONTROL_STANDALONE_HOST_CAPABILITY_MARKERS = {
    "dev.pulp.instance/read@1": "PULP_INSPECT_CAPABILITY_SESSION_DESCRIBE_V1",
    "dev.pulp.state/read@1": "PULP_INSPECT_CAPABILITY_STATE_READ_V1",
    "dev.pulp.gpu/health.read@1": "PULP_INSPECT_CAPABILITY_GPU_HEALTH_READ_V1",
    "dev.pulp.session/control@1": "PULP_INSPECT_CAPABILITY_SESSION_CONTROL_V1",
    "dev.pulp.state/parameter-gesture@1": "PULP_INSPECT_CAPABILITY_STATE_WRITE_V1",
}

SDK_PULP_CONFIG_MEMBER = "pulp-sdk/lib/cmake/Pulp/PulpConfig.cmake"
# The CLI archive's record of the UI mode its own build used. The CLI and the
# SDK are separate builds, so the CLI's Standalone host is judged by this, not
# by the SDK's PulpConfig.cmake.
CLI_UI_MODE_MEMBER = "pulp-cli-ui-mode.json"
CLI_UI_MODE_SCHEMA = "pulp.cli-ui-mode.v1"


def control_standalone_host_capability_sets(ui_from_vellum: bool) -> tuple[tuple[str, ...], ...]:
    """The capability sets a host may declare, given the UI mode resolved for the
    archive being checked (the SDK's own for the SDK, the CLI's for the CLI).

    The contract composition exists only where the UI comes from Vellum, and the
    full composition (with GPU health) only where it does not; either SDK may
    hold the minimal composition when GPU is off.
    """
    excluded = set(
        CONTROL_STANDALONE_HOST_GPU_CAPABILITIES
        if ui_from_vellum
        else CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES
    )
    return tuple(
        entry
        for entry in CONTROL_STANDALONE_HOST_CAPABILITY_SETS
        if not excluded.intersection(entry)
    )


# The UI-mode rule is check_vellum_sdk_staging.py's (the staged-SDK gate),
# kept in step by test_release_artifact_contents.UiModeParity. It is mirrored
# rather than imported because a backfill run copies this verifier alone.
_UI_MODE_RE = re.compile(r'^set\(PULP_SDK_UI_FROM_VELLUM "([^"]*)"\)$')
_UI_MODE_TOKEN = "UI_FROM_VELLUM"
_UI_MODE_READ_RE = re.compile(r"^\s*(?:else)?if\s*\(|^\s*endif\s*\(", re.IGNORECASE)
_UI_MODE_DEREF_RE = re.compile(r"\$\{PULP_SDK_UI_FROM_VELLUM\}")
_UI_MODE_ASSIGN_RE = re.compile(
    r"\b(?:set|unset|option)\s*\(\s*\"?[\w${}]*UI_FROM_VELLUM|^\s*\"?[\w${}]*UI_FROM_VELLUM\b",
    re.IGNORECASE,
)


def _ui_mode_code_lines(text: str) -> list[tuple[int, str]]:
    lines = []
    for number, line in enumerate(text.splitlines(), 1):
        code = line.split("#", 1)[0]
        if _UI_MODE_TOKEN in code:
            lines.append((number, code.rstrip()))
    return lines


def pulp_config_ui_mode(text: str) -> tuple[list[str], str | None]:
    """The PULP_SDK_UI_FROM_VELLUM values PulpConfig.cmake text assigns.

    Only the one form the install writes, a quoted
    ``set(PULP_SDK_UI_FROM_VELLUM "...")`` line, is read. Any other line that
    names the mode, other than a condition or a ``${...}`` read, could change
    what CMake evaluates, so it is returned as the error.
    """
    found = []
    for number, code in _ui_mode_code_lines(text):
        match = _UI_MODE_RE.match(code)
        if match:
            found.append(match.group(1))
        elif not _UI_MODE_ASSIGN_RE.search(code) and (
            _UI_MODE_READ_RE.match(code)
            or _UI_MODE_TOKEN not in _UI_MODE_DEREF_RE.sub("", code)
        ):
            continue
        else:
            return found, (
                f"PulpConfig.cmake:{number} names PULP_SDK_UI_FROM_VELLUM in a form "
                f"the verifier cannot evaluate ({code.strip()!r})"
            )
    return found, None


def sdk_ui_from_vellum(archive: "Archive") -> bool:
    """Whether the archive's PulpConfig.cmake records an SDK whose UI comes from Vellum.

    It must assign PULP_SDK_UI_FROM_VELLUM exactly once, as the install
    writes it, to ON or OFF, and no other installed CMake file may assign it.
    An SDK from before the flag existed assigns it nowhere and reads as one
    with Pulp's own UI.
    """
    names = set(archive.members)
    if SDK_PULP_CONFIG_MEMBER not in names:
        return False
    config = archive.read(SDK_PULP_CONFIG_MEMBER, limit=4 * 1024 * 1024).decode(
        "utf-8", errors="replace"
    )
    found, error = pulp_config_ui_mode(config)
    if error is None and len(found) > 1:
        error = (
            f"PulpConfig.cmake records PULP_SDK_UI_FROM_VELLUM {len(found)} times; "
            "exactly one set(PULP_SDK_UI_FROM_VELLUM \"ON\"|\"OFF\") is allowed"
        )
    if error is None and found and found[0] not in ("ON", "OFF"):
        error = f"PulpConfig.cmake records PULP_SDK_UI_FROM_VELLUM {found[0]!r}, not ON or OFF"
    if error is None:
        cmake_dir = SDK_PULP_CONFIG_MEMBER.rsplit("/", 2)[0] + "/"
        for member in sorted(names):
            if (
                member == SDK_PULP_CONFIG_MEMBER
                or not member.startswith(cmake_dir)
                or not member.endswith(".cmake")
            ):
                continue
            text = archive.read(member, limit=4 * 1024 * 1024).decode("utf-8", errors="replace")
            for number, code in _ui_mode_code_lines(text):
                if _UI_MODE_ASSIGN_RE.search(code):
                    error = (
                        f"{member}:{number} assigns the UI mode ({code.strip()!r}); "
                        "only PulpConfig.cmake may record it"
                    )
                    break
            if error:
                break
    if error:
        raise ContentError(f"{archive.path.name}: {error}")
    return bool(found) and found[0] == "ON"


CONTROL_STANDALONE_HOST_MANIFEST_FIELDS = frozenset(
    {
        "schema",
        "schema_version",
        "profile",
        "target",
        "product_name",
        "bundle_id",
        "build_id",
        "registry_digest",
        "endpoint_included",
        "unsafe_runtime_eval_acknowledged",
        "permission_terms",
        "capabilities",
    }
)
THREEJS_RUNTIME_SDK_MEMBERS = frozenset(
    {
        "pulp-sdk/share/pulp/threejs/build/three.core.js",
        "pulp-sdk/share/pulp/threejs/build/three.module.js",
        "pulp-sdk/share/pulp/threejs/build/three.webgpu.js",
        "pulp-sdk/share/pulp/threejs/examples/jsm/controls/OrbitControls.js",
        "pulp-sdk/share/pulp/threejs/examples/jsm/loaders/GLTFLoader.js",
        "pulp-sdk/share/pulp/threejs/examples/jsm/utils/BufferGeometryUtils.js",
        "pulp-sdk/share/pulp/threejs/examples/jsm/utils/SkeletonUtils.js",
        "pulp-sdk/share/pulp/threejs/LICENSE",
        "pulp-sdk/share/pulp/threejs/package.json",
        "pulp-sdk/share/pulp/threejs/threejs-runtime-manifest.json",
    }
)


class ContentError(RuntimeError):
    pass


def version_tuple(value: str) -> tuple[int, int, int]:
    parts = value.removeprefix("v").split(".")
    if len(parts) != 3 or any(not part.isdigit() for part in parts):
        raise ContentError(f"invalid release version: {value!r}")
    return int(parts[0]), int(parts[1]), int(parts[2])


def control_broker_required(
    platform: str, matrix: ProductMatrix, version: str | None
) -> bool:
    if not platform.startswith("darwin-"):
        return False
    if version is None:
        return matrix.control_broker_floor != "999999.0.0"
    return version_tuple(version) >= version_tuple(matrix.control_broker_floor)


def control_standalone_host_required(
    platform: str, matrix: ProductMatrix, version: str | None
) -> bool:
    if not platform.startswith("darwin-"):
        return False
    if version is None:
        return matrix.control_standalone_host_floor != "999999.0.0"
    return version_tuple(version) >= version_tuple(
        matrix.control_standalone_host_floor
    )


def cli_ui_mode_required(
    platform: str, matrix: "ProductMatrix", version: str | None
) -> bool:
    """Whether the CLI archive must record the UI mode of its own build."""
    return (
        platform in matrix.platforms
        and version is not None
        and version_tuple(version) >= version_tuple(matrix.cli_ui_mode_floor)
    )


def _object_without_duplicate_keys(pairs: list[tuple[str, object]]) -> dict[str, object]:
    """A JSON object, refused when a key repeats (json.loads would keep the last value)."""
    seen: set[str] = set()
    for key, _ in pairs:
        if key in seen:
            raise ValueError(f"duplicate key {key!r}")
        seen.add(key)
    return dict(pairs)


def cli_recorded_ui_from_vellum(archive: "Archive") -> bool:
    """The UI mode the CLI archive records for its own build; refuses anything else."""
    try:
        document = json.loads(
            archive.read(CLI_UI_MODE_MEMBER, limit=4096).decode("utf-8"),
            object_pairs_hook=_object_without_duplicate_keys,
        )
    except (ValueError, UnicodeDecodeError) as exc:
        raise ContentError(f"{archive.path.name}: invalid {CLI_UI_MODE_MEMBER}: {exc}") from exc
    if (
        not isinstance(document, dict)
        or set(document) != {"schema", "ui_from_vellum"}
        or document["schema"] != CLI_UI_MODE_SCHEMA
        or not isinstance(document["ui_from_vellum"], bool)
    ):
        raise ContentError(
            f"{archive.path.name}: {CLI_UI_MODE_MEMBER} must be "
            f'{{"schema": "{CLI_UI_MODE_SCHEMA}", "ui_from_vellum": true|false}}'
        )
    return document["ui_from_vellum"]


def materialized_binding_contract_required(
    matrix: ProductMatrix, version: str | None
) -> bool:
    """Whether the importer payload must carry the sibling JSX contract."""
    if version is None:
        return matrix.materialized_binding_contract_floor != "999999.0.0"
    return version_tuple(version) >= version_tuple(
        matrix.materialized_binding_contract_floor
    )


def platform_family(platform: str) -> str:
    return platform.split("-", 1)[0]


def platform_member_map(
    raw: object, field: str, platforms: tuple[str, ...]
) -> dict[str, frozenset[str]]:
    if not isinstance(raw, dict):
        raise ValueError(f"{field} must be an object of archive member lists")
    keys = set(platforms) | {platform_family(platform) for platform in platforms}
    members = {}
    for key, names in raw.items():
        if key not in keys:
            raise ValueError(f"{field} has an unknown platform key {key!r}")
        if not isinstance(names, list) or any(
            not isinstance(name, str) or not name for name in names
        ):
            raise ValueError(f"{field}[{key!r}] must be a list of archive member paths")
        members[key] = frozenset(names)
    return members


@dataclass(frozen=True)
class ProductMatrix:
    contract_floor: str
    sdk_provenance_floor: str
    capability_handoff_floor: str
    inspector_sdk_floor: str
    control_broker_floor: str
    control_standalone_host_floor: str
    node_runtime_floor: str
    illustrator_import_floor: str
    materialized_binding_contract_floor: str
    gpu_health_contract_floor: str
    gpu_health_v2_contract_floor: str
    gpu_health_run_attestation_contract_floor: str
    gpu_health_run_attestation_verification_contract_floor: str
    gpu_probe_contract_floor: str
    gpu_recipe_catalog_floor: str
    gpu_recipe_catalog_sha256: dict[str, str]
    threejs_runtime_floor: str
    gpu_health_read_contract_floor: str
    gpu_dpr_experiment_contract_floor: str
    gpu_dpr_experiment_v2_contract_floor: str
    gpu_trace_human_review_contract_floor: str
    platforms: tuple[str, ...]
    # The subset of `platforms` a release currently BUILDS and PUBLISHES.
    # `platforms` stays the full historical inventory (per-platform archive
    # verification and library-stem merging key off it for every era), while
    # `active_platforms` is the one-line shipping knob: remove a platform to
    # stop building it, add it back piecemeal later. Absent in the matrix
    # document means "everything" — the pre-knob contract — so historical
    # matrices keep their meaning.
    #
    # THE NARROWING IS PERMANENT PER RELEASE. A published GitHub release is
    # immutable: every tag published while this field is narrow ships without
    # the paused platforms' assets FOREVER — re-running, re-dispatching, or
    # widening the field afterwards cannot add them; only a new tag can. The
    # subset staleness check catches a subset that outlives its allowance,
    # not a release that shipped inside the window. Narrow this field only
    # when incomplete releases in the window are an accepted, decided cost.
    active_platforms: tuple[str, ...]
    cli_contract_declared: bool
    cli_binary_stems: frozenset[str]
    common_cli_members: frozenset[str]
    platform_cli_members: dict[str, frozenset[str]]
    pulp_library_stems: frozenset[str]
    platform_library_stems: dict[str, frozenset[str]]
    common_sdk_members: frozenset[str]
    platform_sdk_members: dict[str, frozenset[str]]
    # Pulp's own UI archives, which an SDK whose UI comes from Vellum does not
    # build and must not ship. Matrices from before that mode list none.
    ui_from_vellum_absent_library_stems: frozenset[str] = frozenset()
    # Platforms whose release builds their UI from Vellum. Matrices from
    # before that mode list none.
    ui_from_vellum_platforms: tuple[str, ...] = ()
    ui_from_vellum_platform_library_stems: dict[str, frozenset[str]] = field(default_factory=dict)
    # The first release whose CLI archive records its own UI mode. Matrices
    # from before the record never require it.
    cli_ui_mode_floor: str = "999999.0.0"
    # The first release whose SDK must carry a whole license text for every
    # third-party library in it.
    sdk_license_texts_floor: str | None = None

    @classmethod
    def load(cls, path: Path, version: str | None = None) -> ProductMatrix:
        try:
            doc = json.loads(
                path.read_text(encoding="utf-8"),
                object_pairs_hook=_object_without_duplicate_keys,
            )
            cli_contract_declared = (
                "cli_binary_stems" in doc and "common_cli_members" in doc
            )
            if ("cli_binary_stems" in doc) != ("common_cli_members" in doc):
                raise ContentError(
                    f"invalid release product matrix {path}: "
                    "CLI contract fields must be declared together"
                )
            platforms = tuple(doc["platforms"])
            if "darwin_sdk_members" in doc and "platform_sdk_members" in doc:
                raise ContentError(
                    f"invalid release product matrix {path}: "
                    "declare only one of darwin_sdk_members and platform_sdk_members"
                )
            sdk_members = (
                doc["platform_sdk_members"]
                if "platform_sdk_members" in doc
                else {"darwin": doc["darwin_sdk_members"]}
            )
            matrix = cls(
                contract_floor=str(doc["contract_floor"]),
                # Historical product matrices predate positive SDK provenance.
                # An absent key therefore means "no release covered by this
                # historical matrix requires the marker", not malformed data.
                sdk_provenance_floor=str(
                    doc.get("sdk_provenance_floor", "999999.0.0")
                ),
                capability_handoff_floor=str(
                    doc.get("capability_handoff_floor", "999999.0.0")
                ),
                inspector_sdk_floor=str(
                    doc.get("inspector_sdk_floor", "999999.0.0")
                ),
                control_broker_floor=str(
                    doc.get("control_broker_floor", "999999.0.0")
                ),
                cli_ui_mode_floor=str(doc.get("cli_ui_mode_floor", "999999.0.0")),
                sdk_license_texts_floor=(
                    str(doc["sdk_license_texts_floor"]) if "sdk_license_texts_floor" in doc else None
                ),
                control_standalone_host_floor=str(
                    doc.get("control_standalone_host_floor", "999999.0.0")
                ),
                node_runtime_floor=str(
                    doc.get("node_runtime_floor", "999999.0.0")
                ),
                illustrator_import_floor=str(
                    doc.get("illustrator_import_floor", "999999.0.0")
                ),
                materialized_binding_contract_floor=str(
                    doc.get("materialized_binding_contract_floor", "999999.0.0")
                ),
                gpu_health_contract_floor=str(
                    doc.get("gpu_health_contract_floor", "999999.0.0")
                ),
                gpu_health_v2_contract_floor=str(
                    doc.get("gpu_health_v2_contract_floor", "999999.0.0")
                ),
                gpu_health_run_attestation_contract_floor=str(
                    doc.get(
                        "gpu_health_run_attestation_contract_floor",
                        "999999.0.0",
                    )
                ),
                gpu_health_run_attestation_verification_contract_floor=str(
                    doc.get(
                        "gpu_health_run_attestation_verification_contract_floor",
                        "999999.0.0",
                    )
                ),
                gpu_probe_contract_floor=str(
                    doc.get("gpu_probe_contract_floor", "999999.0.0")
                ),
                gpu_recipe_catalog_floor=str(
                    doc.get("gpu_recipe_catalog_floor", "999999.0.0")
                ),
                gpu_recipe_catalog_sha256={
                    str(key): str(value)
                    for key, value in doc.get("gpu_recipe_catalog_sha256", {}).items()
                },
                threejs_runtime_floor=str(
                    doc.get("threejs_runtime_floor", "999999.0.0")
                ),
                gpu_health_read_contract_floor=str(
                    doc.get("gpu_health_read_contract_floor", "999999.0.0")
                ),
                gpu_dpr_experiment_contract_floor=str(
                    doc.get("gpu_dpr_experiment_contract_floor", "999999.0.0")
                ),
                gpu_dpr_experiment_v2_contract_floor=str(
                    doc.get("gpu_dpr_experiment_v2_contract_floor", "999999.0.0")
                ),
                gpu_trace_human_review_contract_floor=str(
                    doc.get(
                        "gpu_trace_human_review_contract_floor", "999999.0.0"
                    )
                ),
                platforms=platforms,
                active_platforms=tuple(
                    doc.get("active_platforms", doc["platforms"])
                ),
                cli_contract_declared=cli_contract_declared,
                # Matrices versioned before the import-design CLI payload did
                # not declare CLI members. Their release version selects the
                # exact historical contract during a backfill.
                cli_binary_stems=frozenset(
                    doc.get("cli_binary_stems", LEGACY_CLI_BINARY_STEMS)
                ),
                common_cli_members=frozenset(doc.get("common_cli_members", ())),
                platform_cli_members=platform_member_map(
                    doc.get("platform_cli_members", {}), "platform_cli_members", platforms
                ),
                pulp_library_stems=frozenset(doc["pulp_library_stems"]),
                platform_library_stems={
                    key: frozenset(value)
                    for key, value in doc["platform_library_stems"].items()
                },
                common_sdk_members=frozenset(doc["common_sdk_members"]),
                platform_sdk_members=platform_member_map(
                    sdk_members, "platform_sdk_members", platforms
                ),
                ui_from_vellum_absent_library_stems=frozenset(
                    doc.get("ui_from_vellum_absent_library_stems", ())
                ),
                ui_from_vellum_platform_library_stems=platform_member_map(
                    doc.get("ui_from_vellum_platform_library_stems", {}),
                    "ui_from_vellum_platform_library_stems", platforms,
                ),
                ui_from_vellum_platforms=tuple(
                    doc.get("ui_from_vellum_platforms", ())
                ),
            )
        except (KeyError, TypeError, ValueError, OSError) as exc:
            raise ContentError(f"invalid release product matrix {path}: {exc}") from exc
        sdk_license_texts_required(matrix, version)
        if (
            not matrix.platforms
            or not matrix.cli_binary_stems
            or not matrix.pulp_library_stems
        ):
            raise ContentError(f"invalid release product matrix {path}: empty contract")
        if not matrix.active_platforms:
            raise ContentError(
                f"invalid release product matrix {path}: active_platforms is "
                "empty — a release must ship at least one platform (delete the "
                "field to mean all of them)"
            )
        unknown = set(matrix.active_platforms) - set(matrix.platforms)
        if unknown:
            raise ContentError(
                f"invalid release product matrix {path}: active_platforms "
                f"{sorted(unknown)} not in the platform inventory"
            )
        if not all(isinstance(p, str) for p in matrix.ui_from_vellum_platforms):
            raise ContentError(
                f"invalid release product matrix {path}: ui_from_vellum_platforms "
                "must be a list of platform names"
            )
        unknown = set(matrix.ui_from_vellum_platforms) - set(matrix.platforms)
        if unknown:
            raise ContentError(
                f"invalid release product matrix {path}: ui_from_vellum_platforms "
                f"{sorted(unknown)} not in the platform inventory"
            )
        if (
            matrix.materialized_binding_contract_floor != "999999.0.0"
            and matrix.cli_contract_declared
            and MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER
            not in matrix.common_cli_members
        ):
            raise ContentError(
                f"invalid release product matrix {path}: materialized binding "
                "contract floor is declared without its CLI member"
            )
        for platform in matrix.platforms:
            if platform.startswith("darwin-") and not (
                matrix.platform_sdk_members.get(platform)
                or matrix.platform_sdk_members.get(platform_family(platform))
            ):
                raise ContentError(
                    f"invalid release product matrix {path}: no SDK members "
                    f"declared for {platform}; an empty or missing darwin "
                    "entry would drop the AudioUnit SDK requirements"
                )
        if not any(p.startswith("darwin-") for p in matrix.active_platforms):
            raise ContentError(
                f"invalid release product matrix {path}: active_platforms must "
                "include a darwin platform — the Sparkle appcast is generated "
                "from the darwin legs' min-OS floors"
            )
        version_tuple(matrix.contract_floor)
        version_tuple(matrix.sdk_provenance_floor)
        version_tuple(matrix.capability_handoff_floor)
        version_tuple(matrix.inspector_sdk_floor)
        version_tuple(matrix.materialized_binding_contract_floor)
        version_tuple(matrix.control_broker_floor)
        version_tuple(matrix.control_standalone_host_floor)
        return matrix


def sdk_license_texts_required(matrix: ProductMatrix, version: str | None) -> bool:
    floor = matrix.sdk_license_texts_floor
    if floor is not None and version_tuple(floor) <= version_tuple(SDK_LICENSE_TEXTS_FLOOR):
        return version is not None and version_tuple(version) >= version_tuple(floor)
    if floor is not None or (version is not None
                             and version_tuple(version) >= version_tuple(SDK_LICENSE_TEXTS_FLOOR)):
        raise ContentError(f"invalid or missing sdk_license_texts_floor (expected at most {SDK_LICENSE_TEXTS_FLOOR})")
    return False


DEFAULT_MATRIX = ProductMatrix.load(DEFAULT_MATRIX_PATH)
PLATFORMS = DEFAULT_MATRIX.platforms


@dataclass(frozen=True)
class Member:
    name: str
    raw_name: str
    mode: int


_ZIP_DOS_DIRECTORY = 0x10
_S_IFMT = 0o170000
_S_IFDIR = 0o040000
_S_IFREG = 0o100000


def _zip_entry_kind(info: zipfile.ZipInfo) -> str:
    """A ZIP entry's kind from all of its metadata, which must agree.

    A directory is named with a trailing slash; its Unix type is absent or
    directory, and its DOS directory bit may be set or clear. A file has no
    trailing slash, a regular-file Unix type or none, and no DOS directory
    attribute. Any other combination (a link, a device, or metadata that
    contradicts the name) is refused as an unsupported entry.
    """
    unix_type = (info.external_attr >> 16) & _S_IFMT
    dos_dir = bool(info.external_attr & _ZIP_DOS_DIRECTORY)
    if info.filename.endswith("/"):
        return "dir" if unix_type in (0, _S_IFDIR) else f"directory-named type {unix_type:o}"
    if unix_type in (0, _S_IFREG) and not dos_dir:
        return "file"
    return f"type {unix_type:o}" + (" with a directory attribute" if dos_dir else "")


# Generous bounds, far above any release (the largest, a Windows SDK, holds
# about 5,000 entries and 1.8 GB), that stop a crafted archive from exhausting
# the verifier.
MAX_ARCHIVE_ENTRIES = 100_000
MAX_ARCHIVE_ENTRY_BYTES = 4 * 1024**3
MAX_ARCHIVE_TOTAL_BYTES = 16 * 1024**3
MAX_ARCHIVE_METADATA_BYTES = 64 * 1024**2
MAX_ARCHIVE_PATH_DEPTH = 128
# Depth and entry limits alone still permit millions of distinct trie nodes.
MAX_ARCHIVE_PATH_NODES = 200_000


def fold_member_path(name: str) -> str:
    """The path as a case-insensitive, normalizing filesystem sees it: NFC,
    case-folded, each segment without trailing dots or spaces (Windows drops
    them). Two entries that fold alike extract to one file somewhere."""
    return "/".join(
        unicodedata.normalize("NFC", segment).casefold().rstrip(". ")
        for segment in name.split("/")
    )


def archive_entry_path(raw: str, is_dir: bool) -> str:
    """The entry's path, or ContentError: relative POSIX only.

    One trailing slash is allowed on a directory. Refused everywhere: an empty
    path, a backslash, a colon (a Windows drive or stream), a leading slash, and
    an empty, "." or ".." segment. Nothing is rewritten, so the path compared
    against the product matrix is the path the archive stores.
    """
    name = raw[:-1] if is_dir and raw.endswith("/") else raw
    if name.count("/") >= MAX_ARCHIVE_PATH_DEPTH:
        raise ContentError(f"archive member path depth exceeds the {MAX_ARCHIVE_PATH_DEPTH} limit")
    segments = name.split("/")
    if (
        not name
        or "\\" in name
        or ":" in name
        or name.startswith("/")
        or any(ord(char) < 0x20 or ord(char) == 0x7F for char in name)
        or any(segment in ("", ".", "..") for segment in segments)
        or any(fold_member_path(segment) in ("", ".", "..") for segment in segments)
    ):
        raise ContentError(f"unsafe archive member path: {raw!r}")
    return name


# Names Windows maps to a device in any directory, with or without an
# extension, and the characters no Windows filename may hold (the colon,
# backslash and control characters are refused on every platform above).
_WINDOWS_RESERVED_NAMES = frozenset(
    {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}
    | {f"{device}{digit}" for device in ("COM", "LPT") for digit in "0123456789¹²³"}
)
_WINDOWS_INVALID_CHARS = frozenset('<>"|?*')


def windows_entry_path(name: str) -> str:
    """`name` (already a safe POSIX path), or ContentError when a Windows
    extraction could not create it: a segment that names a device (CON, NUL,
    COM1, "aux.h" and so on), holds a character Windows forbids, or exceeds
    the 255 UTF-16 code-unit component limit."""
    for segment in name.split("/"):
        if sum(2 if ord(char) > 0xFFFF else 1 for char in segment) > 255:
            raise ContentError(
                f"unsafe archive member path for Windows: {name!r} has a component "
                "exceeding 255 UTF-16 code units"
            )
        bad = sorted(set(segment) & _WINDOWS_INVALID_CHARS)
        if bad:
            raise ContentError(
                f"unsafe archive member path for Windows: {name!r} holds {''.join(bad)!r}"
            )
        if segment.split(".", 1)[0].rstrip(" ").upper() in _WINDOWS_RESERVED_NAMES:
            raise ContentError(
                f"unsafe archive member path for Windows: {name!r} names the reserved "
                f"Windows device {segment!r}"
            )
    return name


@dataclass
class _ArchivePathNode:
    children: dict[str, _ArchivePathNode] = field(default_factory=dict)
    file_name: str | None = None


def validate_archive_entries(
    archive_name: str, entries: list[tuple[str, str, int]], *, windows: bool = False
) -> dict[str, "Member"]:
    """Check every entry, then return the regular files as members.

    An entry is a regular file or a directory, with a safe path (on Windows,
    also one Windows can create). No path appears twice, whatever the kinds,
    and no file is an ancestor of another entry. All of it holds before any
    inventory check, so nothing is set aside unchecked.
    """
    if len(entries) > MAX_ARCHIVE_ENTRIES:
        raise ContentError(
            f"{archive_name}: {len(entries)} entries exceeds the {MAX_ARCHIVE_ENTRIES} limit"
        )
    kinds: dict[str, str] = {}
    members: dict[str, Member] = {}
    paths = _ArchivePathNode()
    node_count = 1
    for raw_name, kind, mode in entries:
        if kind not in ("file", "dir"):
            raise ContentError(
                f"{archive_name}: unsupported archive entry {raw_name!r} ({kind}); "
                "a release archive holds regular files and directories only"
            )
        name = archive_entry_path(raw_name, kind == "dir")
        if windows:
            try:
                windows_entry_path(name)
            except ContentError as exc:
                raise ContentError(f"{archive_name}: {exc}") from exc
        # Paths are compared folded, so a case, Unicode-normalization or
        # trailing-dot variant counts as the same path.
        folded = fold_member_path(name)
        if folded in kinds:
            raise ContentError(f"{archive_name}: duplicate archive member {name!r}")
        kinds[folded] = kind
        # Walk components once, without constructing/hashing every prefix.
        # A node's children also catch a file added after its descendants.
        node = paths
        for part in folded.split("/"):
            if node.file_name is not None:
                raise ContentError(
                    f"{archive_name}: archive entry {folded!r} lies under the file {node.file_name!r}"
                )
            if part not in node.children:
                if node_count >= MAX_ARCHIVE_PATH_NODES:
                    raise ContentError(
                        f"{archive_name}: archive path nodes exceeds the {MAX_ARCHIVE_PATH_NODES} limit"
                    )
                node.children[part] = _ArchivePathNode()
                node_count += 1
            node = node.children[part]
        if kind == "file":
            if node.children:
                raise ContentError(
                    f"{archive_name}: archive entry lies under the file {folded!r}"
                )
            node.file_name = folded
            members[name] = Member(name, raw_name, mode)
    return members


def _zip_name(raw: bytes, flags: int) -> str:
    try:
        name = raw.decode("utf-8" if flags & 0x800 else "cp437")
    except UnicodeDecodeError as exc:
        raise ContentError("invalid ZIP member name encoding") from exc
    archive_entry_path(name, name.endswith("/"))
    return name


def _read_exact(handle, size: int) -> bytes:
    data = handle.read(size)
    if len(data) != size:
        raise ContentError("truncated archive record")
    return data


def _require_zip_directory(path: Path) -> None:
    """Bound the inventory before ZipFile materializes it, and account for
    every central/end record through EOF (including ZIP64 and comments)."""
    with path.open("rb") as handle:
        size = handle.seek(0, 2)
        start = max(0, size - 65535 - 22)
        handle.seek(start)
        tail = handle.read()
        # ZipFile first accepts a complete commentless record at EOF, so a
        # field inside it that repeats the marker must not be searched for.
        if len(tail) >= 22 and tail[-22:-18] == b"PK\x05\x06" and tail[-2:] == b"\0\0":
            end = len(tail) - 22
            fields = struct.unpack_from("<4s4H2IH", tail, end)
        else:
            end = tail.rfind(b"PK\x05\x06")
        # ZipFile also selects the last signature. Reject ambiguous comments
        # rather than validating one record and letting it allocate from another.
        if end >= 0:
            if end + 22 > len(tail):
                end = -1
            else:
                fields = struct.unpack_from("<4s4H2IH", tail, end)
                if end + 22 + fields[-1] != len(tail):
                    end = -1
        if end < 0:
            raise ContentError(f"{path.name}: invalid ZIP ending or comment length")
        _, disk, cd_disk, disk_count, count, cd_size, cd_offset, _ = fields
        boundary = start + end
        if disk or cd_disk or disk_count != count:
            raise ContentError(f"{path.name}: inconsistent or multi-disk ZIP ending")
        if boundary >= 20:
            handle.seek(boundary - 20)
            locator = handle.read(20)
            if locator[:4] == b"PK\x06\x07":
                _, zip64_disk, offset, disks = struct.unpack("<4sIQI", locator)
                if zip64_disk or disks != 1:
                    raise ContentError(f"{path.name}: multi-disk ZIP64 archive")
                # ZipFile reads a fixed 56-byte ZIP64 end record immediately
                # before the locator; it cannot interpret extensible data.
                if offset != boundary - 20 - 56:
                    raise ContentError(f"{path.name}: unsupported ZIP64 end-record extent")
                handle.seek(offset)
                record = _read_exact(handle, 56)
                (signature, length, _made, _needed, disk64, cd_disk64,
                 disk_count64, count64, size64, offset64) = struct.unpack("<4sQ2H2I4Q", record)
                if (signature != b"PK\x06\x06" or length != 44
                        or offset + 12 + length != boundary - 20
                        or disk64 or cd_disk64 or disk_count64 != count64):
                    raise ContentError(f"{path.name}: invalid ZIP64 ending")
                if any(old != sentinel and old != new for old, new, sentinel in (
                    (count, count64, 0xFFFF), (cd_size, size64, 0xFFFFFFFF),
                    (cd_offset, offset64, 0xFFFFFFFF),
                )):
                    raise ContentError(f"{path.name}: inconsistent ZIP64 ending")
                count, cd_size, cd_offset = count64, size64, offset64
                boundary = offset
        if cd_offset + cd_size != boundary:
            raise ContentError(f"{path.name}: unlisted data around ZIP central directory")
        if cd_size > MAX_ARCHIVE_METADATA_BYTES:
            raise ContentError(f"{path.name}: ZIP central metadata exceeds the limit")
        if count > MAX_ARCHIVE_ENTRIES:
            raise ContentError(f"{path.name}: {count} entries exceeds the {MAX_ARCHIVE_ENTRIES} limit")
        handle.seek(cd_offset)
        actual_count = 0
        while handle.tell() < boundary:
            actual_count += 1
            if actual_count > MAX_ARCHIVE_ENTRIES:
                raise ContentError(f"{path.name}: {actual_count} entries exceeds the {MAX_ARCHIVE_ENTRIES} limit")
            header = _read_exact(handle, 46)
            if header[:4] != b"PK\x01\x02":
                raise ContentError(f"{path.name}: invalid ZIP central record")
            flags = int.from_bytes(header[8:10], "little")
            name_size, extra_size, comment_size, entry_disk = struct.unpack_from("<4H", header, 28)
            if entry_disk or handle.tell() + name_size + extra_size + comment_size > boundary:
                raise ContentError(f"{path.name}: invalid ZIP central record extent")
            raw_name = _read_exact(handle, name_size)
            _zip_name(raw_name, flags)
            central_extra = _read_exact(handle, extra_size)
            _validate_zip_extra(central_extra, raw_name, flags)
            central_sizes = _validate_central_zip64(central_extra, header)
            if central_sizes is not None:
                saved = handle.tell()
                local_offset = central_sizes[2]
                if local_offset >= cd_offset:
                    raise ContentError(f"{path.name}: ZIP64 local-header offset reaches the central directory")
                handle.seek(local_offset)
                local_header = _read_exact(handle, 30)
                if local_header[:4] != b"PK\x03\x04":
                    raise ContentError(f"{path.name}: ZIP64 local-header offset is not a local record")
                local_flags = int.from_bytes(local_header[6:8], "little")
                local_compressed = int.from_bytes(local_header[18:22], "little")
                local_size = int.from_bytes(local_header[22:26], "little")
                local_name_size, local_extra_size = struct.unpack_from("<2H", local_header, 26)
                handle.seek(local_name_size, 1)
                local_extra = _read_exact(handle, local_extra_size)
                if not (local_flags & 0x08):
                    local_size, local_compressed = _zip64_local_sizes(
                        local_extra, local_size, local_compressed
                    )
                    if (central_sizes[0], central_sizes[1]) != (local_compressed, local_size):
                        raise ContentError(f"{path.name}: central ZIP64 sizes disagree with the local header")
                handle.seek(saved)
            handle.seek(comment_size, 1)
        if handle.tell() != boundary or actual_count != count:
            raise ContentError(f"{path.name}: ZIP central entry count mismatch")


def _zip_extra_fields(extra: bytes):
    offset = 0
    while offset < len(extra):
        if offset + 4 > len(extra):
            raise ContentError("truncated ZIP extra field")
        tag, length = struct.unpack_from("<HH", extra, offset)
        offset += 4
        if offset + length > len(extra):
            raise ContentError("truncated ZIP extra field")
        yield tag, extra[offset:offset + length]
        offset += length


def _validate_zip_extra(extra: bytes, raw_name: bytes, flags: int) -> None:
    # A Unicode Path field can replace ZipInfo.filename after its constructor
    # sanitizes NULs/separators. Permit it only when both interpretations name
    # the same safe path, including on readers that ignore the extra field.
    seen = False
    for tag, data in _zip_extra_fields(extra):
        # ZIP64, timestamps, UID/GID and Unicode names/comments are supported.
        # Other extensions can override type/mode or install ACLs even when
        # the central external attributes describe a plain regular file.
        if tag not in (0x0001, 0x000A, 0x5455, 0x5855, 0x7855, 0x7875, 0x7075, 0x6375):
            raise ContentError(f"unsupported ZIP extra field: 0x{tag:04x}")
        # NTFS is an extensible namespace too; only its timestamp attribute
        # is supported, not arbitrary attributes under an otherwise safe tag.
        if tag == 0x000A and (len(data) != 32 or data[:8] != b"\0\0\0\0\x01\0\x18\0"):
            raise ContentError("unsupported ZIP NTFS metadata: only timestamps are accepted")
        if tag != 0x7075:
            continue
        if seen or len(data) < 5 or data[0] != 1 or int.from_bytes(data[1:5], "little") != zlib.crc32(raw_name):
            raise ContentError("invalid ZIP Unicode path extra field")
        seen = True
        name = _zip_name(data[5:], 0x800)
        if name != _zip_name(raw_name, flags):
            raise ContentError("ZIP Unicode path disagrees with stored member name")


def _validate_central_zip64(extra: bytes, header: bytes) -> tuple[int, int, int] | None:
    """A central ZIP64 field must be unique and hold exactly the values that
    the 0xFFFFFFFF sentinels in the fixed header promise. ZipFile lets a later
    duplicate overwrite an earlier one, so a repeated or oversized field would
    let two readers disagree about a member's size or offset."""
    fields = [data for tag, data in _zip_extra_fields(extra) if tag == 1]
    if len(fields) > 1:
        raise ContentError("duplicate ZIP64 extra field")
    compressed, size, offset = (int.from_bytes(header[start:start + 4], "little") for start in (20, 24, 42))
    wanted = 8 * sum(value == 0xFFFFFFFF for value in (size, compressed, offset))
    present = len(fields[0]) if fields else 0
    # A present but empty field is not an absent one: readers that look the
    # field up by tag see a zero-length record where others see none.
    if present != wanted or bool(fields) != bool(wanted):
        raise ContentError("contradictory ZIP64 central metadata: field length does not match the header sentinels")
    if not fields:
        return None
    values = iter(int.from_bytes(fields[0][index:index + 8], "little")
                  for index in range(0, len(fields[0]), 8))
    resolved_size = next(values) if size == 0xFFFFFFFF else size
    resolved_compressed = next(values) if compressed == 0xFFFFFFFF else compressed
    resolved_offset = next(values) if offset == 0xFFFFFFFF else offset
    return resolved_compressed, resolved_size, resolved_offset


def _zip64_local_sizes(extra: bytes, size: int, compressed: int) -> tuple[int, int]:
    values = None
    for tag, data in _zip_extra_fields(extra):
        if tag == 1:
            if values is not None:
                raise ContentError("duplicate ZIP64 extra field")
            values = data
    # A local ZIP64 field always carries the (size, compressed) pair, and only
    # then; a reader that takes the pair positionally must see what we see.
    wanted = 16 if 0xFFFFFFFF in (size, compressed) else 0
    if (len(values) if values is not None else 0) != wanted or (values is not None) != bool(wanted):
        raise ContentError("contradictory ZIP64 local metadata: field must hold both sizes exactly when a header size is a sentinel")
    if values is not None:
        pair = (int.from_bytes(values[:8], "little"), int.from_bytes(values[8:16], "little"))
        # The value paired with a non-sentinel header size is redundant and
        # must agree with it, or readers using the full pair see other sizes.
        if (size != 0xFFFFFFFF and size != pair[0]) or (compressed != 0xFFFFFFFF and compressed != pair[1]):
            raise ContentError("contradictory ZIP64 local metadata: ZIP64 size disagrees with the header")
        size, compressed = pair
    return size, compressed


def _check_zip_payload(handle, info: zipfile.ZipInfo, archive_name: str, total: int) -> int:
    """Count the actual expansion: ZipExtFile truncates at the declared size,
    which would conceal extra deflate output and defeat the byte budgets."""
    remaining = info.compress_size
    decoder = zlib.decompressobj(-zlib.MAX_WBITS) if info.compress_type == zipfile.ZIP_DEFLATED else None
    actual = crc = 0
    while remaining:
        chunk = _read_exact(handle, min(remaining, 64 * 1024))
        remaining -= len(chunk)
        while chunk:
            try:
                data = decoder.decompress(chunk, 64 * 1024) if decoder else chunk
            except zlib.error as exc:
                raise ContentError(f"{archive_name}: invalid ZIP deflate payload") from exc
            actual += len(data)
            _count_entry_size(archive_name, info.filename, actual, 0)
            total = _count_entry_size(archive_name, info.filename, len(data), total)
            crc = zlib.crc32(data, crc)
            if decoder and (decoder.unused_data or (decoder.eof and remaining)):
                raise ContentError(f"{archive_name}: data follows ZIP deflate stream")
            chunk = decoder.unconsumed_tail if decoder else b""
    if (decoder and not decoder.eof) or actual != info.file_size or crc != info.CRC:
        raise ContentError(f"{archive_name}: ZIP entry {info.filename!r} not readable as listed (size/CRC/stream mismatch)")
    if info.is_dir() and actual:
        raise ContentError(f"{archive_name}: nonempty ZIP directory payload")
    return total


def _require_contiguous_zip_records(path: Path, archive: zipfile.ZipFile) -> None:
    """Reconcile every local record and payload with its central entry."""
    position = total = 0
    with path.open("rb") as handle:
        for info in sorted(archive.infolist(), key=lambda info: info.header_offset):
            if info.header_offset != position:
                raise ContentError(f"{path.name}: unlisted data before zip entry {info.filename!r}")
            header = _read_exact(handle, 30)
            if header[:4] != b"PK\x03\x04":
                raise ContentError(f"{path.name}: bad local header for {info.filename!r}")
            (_, _version, flags, method, _time, _date, crc, compressed,
             size, name_length, extra_length) = struct.unpack("<4s5H3I2H", header)
            raw_name = _read_exact(handle, name_length)
            name = _zip_name(raw_name, flags)
            if name != info.orig_filename or flags != info.flag_bits or method != info.compress_type:
                raise ContentError(f"{path.name}: ZIP entry {name!r} not readable as listed (local name/flags/compression)")
            zip64 = size == 0xFFFFFFFF or compressed == 0xFFFFFFFF
            extra = _read_exact(handle, extra_length)
            _validate_zip_extra(extra, raw_name, flags)
            size, compressed = _zip64_local_sizes(extra, size, compressed)
            expected = (info.CRC, info.compress_size, info.file_size)
            observed = (crc, compressed, size)
            if flags & 8:
                consistent = all(value in (0, wanted) for value, wanted in zip(observed, expected))
            else:
                consistent = observed == expected
            if not consistent:
                raise ContentError(f"{path.name}: inconsistent ZIP local CRC or sizes")
            if handle.tell() + info.compress_size > archive.start_dir:
                raise ContentError(f"{path.name}: ZIP payload overlaps central directory")
            total = _check_zip_payload(handle, info, path.name, total)
            if flags & 8:
                # A descriptor may omit its signature; CRC itself may equal
                # that signature, so match the complete tuple, not just 4 bytes.
                descriptor_start = handle.tell()
                layout = "<IQQ" if zip64 else "<III"
                length = struct.calcsize(layout)
                descriptor = handle.read(length + 4)
                matched = False
                for skip in (0, 4):
                    if skip and descriptor[:4] != b"PK\x07\x08":
                        continue
                    if len(descriptor) >= length + skip and struct.unpack_from(layout, descriptor, skip) == expected:
                        handle.seek(descriptor_start + length + skip)
                        matched = True
                        break
                if not matched:
                    raise ContentError(f"{path.name}: inconsistent ZIP data descriptor")
            position = handle.tell()
        if position != archive.start_dir:
            raise ContentError(f"{path.name}: unlisted data before the zip central directory")


def _count_entry_size(archive_name: str, entry: str, size: int, total: int) -> int:
    if size > MAX_ARCHIVE_ENTRY_BYTES:
        raise ContentError(f"{archive_name}: entry {entry!r} exceeds the per-entry size limit")
    total += size
    if total > MAX_ARCHIVE_TOTAL_BYTES:
        raise ContentError(f"{archive_name}: total uncompressed size exceeds the limit")
    return total


class Archive:
    """Format-neutral, path-safe archive reader.

    Windows SDK artifacts retain the historical ``.tar.gz`` name even though
    PowerShell produces ZIP data, so detection must use bytes rather than the
    suffix.
    """

    def __init__(self, path: Path, fmt: str | None = None):
        """Open `path` as `fmt` ("zip" or "tar"), the format
        require_archive_format() decided for it. Without one the format is read
        from the bytes, as require_archive_format() reads it."""
        self.path = path
        if fmt is None:
            fmt = "zip" if _archive_head(path).startswith(_ZIP_MAGIC) else "tar"
        if fmt not in ("zip", "tar"):
            raise ContentError(f"{path.name}: unknown archive format {fmt!r}")
        self._zip: zipfile.ZipFile | None = None
        self._tar: tarfile.TarFile | None = None
        self.stored_paths: list[str] = []
        # Every entry is (raw name, kind, mode), classified from the format's own
        # metadata, then checked by one validator for both formats.
        entries: list[tuple[str, str, int]] = []
        if fmt == "zip":
            _require_zip_directory(path)
            try:
                self._zip = zipfile.ZipFile(path)
            except (zipfile.BadZipFile, OSError) as exc:
                raise ContentError(f"{path.name}: not a readable zip archive") from exc
            total = 0
            for info in self._zip.infolist():
                if info.flag_bits & 0x1:
                    raise ContentError(f"{path.name}: encrypted zip entry {info.filename!r}")
                if info.flag_bits & ~(0x0006 | 0x0008 | 0x0800):
                    raise ContentError(f"{path.name}: unsupported ZIP flags for {info.filename!r}")
                if info.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
                    raise ContentError(
                        f"{path.name}: zip entry {info.filename!r} uses compression "
                        f"method {info.compress_type}; only stored and deflate are accepted"
                    )
                total = _count_entry_size(path.name, info.filename, info.file_size, total)
                entries.append((info.filename, _zip_entry_kind(info),
                                (info.external_attr >> 16) & 0o7777))
        else:
            self.stored_paths = _require_tar_framing(path)
            try:
                self._tar = tarfile.open(path, "r:gz")
            except (tarfile.TarError, OSError) as exc:
                raise ContentError(f"{path.name}: not a readable gzip tar archive") from exc
            total = 0
            for info in self._tar:
                if len(entries) >= MAX_ARCHIVE_ENTRIES:
                    raise ContentError(f"{path.name}: entries exceeds the {MAX_ARCHIVE_ENTRIES} limit")
                # Only plain regular files: tarfile's isreg() also admits
                # contiguous and GNU sparse entries, whose extracted bytes the
                # reader would not read back the same way.
                if info.type in (tarfile.REGTYPE, tarfile.AREGTYPE) and not info.issparse():
                    kind = "file"
                elif info.type == tarfile.DIRTYPE:
                    kind = "dir"
                elif info.issym():
                    kind = "symlink"
                elif info.islnk():
                    kind = "hard link"
                else:
                    kind = f"special entry (type {info.type!r})"
                total = _count_entry_size(path.name, info.name, info.size, total)
                # The full mode, special bits included: an exact mode check
                # must see a setuid, setgid or sticky bit, not a stripped mode.
                entries.append((info.name, kind, info.mode & 0o7777))
        self.members = validate_archive_entries(path.name, entries)
        self.folded_names = frozenset(fold_member_path(name) for name in self.members)
        # Every entry's mode, directories included, for the archive-wide mode
        # checks (the members map holds files only).
        self.entry_modes = {
            archive_entry_path(raw, kind == "dir"): mode for raw, kind, mode in entries
        }
        if self._zip is not None:
            _require_contiguous_zip_records(path, self._zip)

    def has_folded(self, name: str) -> bool:
        """Whether a member folds to the same path as `name`."""
        return fold_member_path(name) in self.folded_names

    @property
    def preserves_modes(self) -> bool:
        return self._tar is not None

    @staticmethod
    def _safe_name(raw: str) -> str:
        return archive_entry_path(raw, raw.endswith("/"))

    def open_member(self, name: str) -> BinaryIO:
        if name not in self.members:
            raise ContentError(f"{self.path.name}: missing member {name}")
        raw_name = self.members[name].raw_name
        if self._zip is not None:
            open_zip_member = self._zip.open  # ZipFile members are binary streams.
            return open_zip_member(raw_name)
        assert self._tar is not None
        handle = self._tar.extractfile(self._tar.getmember(raw_name))
        if handle is None:
            raise ContentError(f"{self.path.name}: cannot read member {name}")
        return handle

    def read(self, name: str, *, limit: int = 1024 * 1024) -> bytes:
        with self.open_member(name) as handle:
            data = handle.read(limit + 1)
        if len(data) > limit:
            raise ContentError(f"{self.path.name}: {name} exceeds read limit")
        return data

    def close(self) -> None:
        if self._zip is not None:
            self._zip.close()
        if self._tar is not None:
            self._tar.close()

    def __enter__(self) -> Archive:
        return self

    def __exit__(self, *_args: object) -> None:
        self.close()


_ZIP_MAGIC = (b"PK\x03\x04", b"PK\x05\x06")
_GZIP_MAGIC = b"\x1f\x8b"


def _require_single_gzip_member(path: Path) -> None:
    """One complete gzip member, with bounded expansion including TAR framing."""
    decompressor = zlib.decompressobj(16 + zlib.MAX_WBITS)
    expanded = 0
    # Payload budgets exclude headers and block padding. Bound those too,
    # without charging a valid archive's framing against its product bytes.
    limit = MAX_ARCHIVE_TOTAL_BYTES + (MAX_ARCHIVE_ENTRIES + 1) * 1024 + tarfile.RECORDSIZE
    with path.open("rb") as handle:
        while chunk := handle.read(64 * 1024):
            if decompressor.eof:
                raise ContentError(f"{path.name}: data follows the gzip stream")
            try:
                while chunk:
                    expanded += len(decompressor.decompress(chunk, 64 * 1024))
                    if expanded > limit:
                        raise ContentError(f"{path.name}: total uncompressed size including TAR framing exceeds the limit")
                    if decompressor.eof:
                        if decompressor.unused_data or decompressor.unconsumed_tail:
                            raise ContentError(f"{path.name}: data follows the gzip stream")
                        break
                    chunk = decompressor.unconsumed_tail
            except zlib.error as exc:
                raise ContentError(f"{path.name}: not a valid gzip stream: {exc}") from exc
    if not decompressor.eof:
        raise ContentError(f"{path.name}: truncated gzip stream")
    if decompressor.unused_data:
        raise ContentError(f"{path.name}: data follows the gzip stream")


def _tar_pax_fields(data: bytes) -> dict[str, str]:
    fields = {}
    offset = 0
    while offset < len(data):
        space = data.find(b" ", offset, offset + 21)
        length_text = data[offset:space] if space >= 0 else b""
        if not length_text or not length_text.isdigit():
            raise ContentError("invalid TAR PAX record length")
        length = int(length_text)
        if offset + length > len(data) or length <= len(length_text) + 3:
            raise ContentError("invalid TAR PAX record extent")
        record = data[space + 1:offset + length]
        key, separator, value = record[:-1].partition(b"=")
        if not separator or not key or not record.endswith(b"\n"):
            raise ContentError("invalid TAR PAX record")
        key = key.decode("utf-8", "surrogateescape")
        # ACLs and xattrs can grant permissions/capabilities that mode bits
        # cannot describe. Reject the namespaces, including encoded names,
        # before duplicate keys or empty values can hide a stored record.
        if any(key == prefix or key.startswith(prefix + ".") for prefix in (
            "SCHILY.acl", "SUN.acl", "LIBARCHIVE.acl",
            "SCHILY.xattr", "LIBARCHIVE.xattr",
            "SCHILY.fflags", "LIBARCHIVE.fflags",
        )):
            raise ContentError(f"unsupported archive entry: permission-affecting TAR PAX metadata {key!r}")
        if (key.startswith("GNU.sparse") or key == "SCHILY.realsize"
                or (key == "SCHILY.filetype" and value == b"sparse")):
            raise ContentError("unsupported archive entry: sparse or special TAR PAX metadata")
        decoded = value.decode("utf-8", "surrogateescape")
        if key in ("path", "size") and key in fields and fields[key] != decoded:
            raise ContentError(f"conflicting duplicate TAR PAX field {key!r}")
        fields[key] = decoded
        offset += length
    return fields


def _require_tar_framing(path: Path) -> list[str]:
    """Walk physical headers, data and zero padding through decompressed EOF.
    tarfile intentionally stops at a single zero block or a bad next header;
    neither proves that the bytes after its inventory are a valid TAR ending.
    """
    count = total = extensions = metadata = 0
    global_pax: dict[str, str] = {}
    local_pax: dict[str, str] = {}
    pending_local = False
    pending_paths: list[str] = []
    pending_longnames: list[str] = []
    pending_extension = False
    # Preserve fallback and extension names for target-specific validation;
    # tarfile exposes only the effective name after applying overrides.
    stored_paths: list[str] = []
    try:
        with gzip.open(path, "rb") as handle:
            while True:
                header = _read_exact(handle, 512)
                if not any(header):
                    if pending_extension or any(_read_exact(handle, 512)):
                        raise ContentError(f"{path.name}: invalid TAR terminator")
                    padding = 0
                    while chunk := handle.read(64 * 1024):
                        padding += len(chunk)
                        if any(chunk) or padding > MAX_ARCHIVE_METADATA_BYTES:
                            raise ContentError(f"{path.name}: invalid TAR trailing padding")
                    if padding % 512:
                        raise ContentError(f"{path.name}: partial TAR trailing block")
                    return stored_paths
                count += 1
                if count > MAX_ARCHIVE_ENTRIES:
                    raise ContentError(f"{path.name}: {count} entries exceeds the {MAX_ARCHIVE_ENTRIES} limit")
                try:
                    info = tarfile.TarInfo.frombuf(header, "utf-8", "surrogateescape")
                except tarfile.HeaderError as exc:
                    raise ContentError(f"{path.name}: invalid TAR header: {exc}") from exc
                if info.type == tarfile.GNUTYPE_SPARSE:
                    raise ContentError(f"{path.name}: unsupported archive entry (GNU sparse)")
                extension = info.type in (tarfile.XHDTYPE, tarfile.XGLTYPE, tarfile.SOLARIS_XHDTYPE, tarfile.GNUTYPE_LONGNAME, tarfile.GNUTYPE_LONGLINK)
                size = info.size
                # A PAX replacement cannot make an invalid stored size valid.
                if size < 0:
                    raise ContentError(f"{path.name}: negative TAR payload size")
                # PAX can override the size, but the stored header field is
                # what readers that ignore PAX use: both must be zero.
                if info.isdir() and size:
                    raise ContentError(f"{path.name}: nonempty TAR directory payload")
                if not extension:
                    # Overrides can hide an unsafe base path, and TarInfo
                    # strips repeated directory slashes. Validate every stored
                    # path independently before using normalized inventory names.
                    if info.type in (tarfile.REGTYPE, tarfile.AREGTYPE, tarfile.DIRTYPE):
                        raw_name = header[:100].split(b"\0", 1)[0].decode("utf-8", "surrogateescape")
                        prefix = header[345:500].split(b"\0", 1)[0].decode("utf-8", "surrogateescape")
                        if prefix and info.type not in tarfile.GNU_TYPES:
                            raw_name = prefix + "/" + raw_name
                        # PAX/GNU writers truncate long fallback names to 100
                        # bytes, which can land on a separator even for a file.
                        truncated_override = (
                            (bool(pending_paths) or "path" in global_pax)
                            and b"\0" not in header[:100]
                        )
                        stored_paths.append(archive_entry_path(raw_name, info.isdir() or truncated_override))
                    for stored_path in pending_paths:
                        stored_paths.append(archive_entry_path(stored_path, info.isdir()))
                    if "path" in global_pax:
                        stored_paths.append(archive_entry_path(global_pax["path"], info.isdir()))
                    pending_paths = []
                    # tarfile computes its data offset before applying global
                    # size. Only a matching global size has one interpretation.
                    if "size" in global_pax and global_pax["size"] != str(info.size):
                        raise ContentError(f"{path.name}: conflicting global TAR PAX size")
                    metadata += sum(len(key) + len(value) + 64 for key, value in global_pax.items())
                    if metadata > MAX_ARCHIVE_METADATA_BYTES:
                        raise ContentError(f"{path.name}: TAR metadata exceeds the limit")
                    attributes = global_pax | local_pax
                    # Readers differ on GNU/PAX precedence. Competing
                    # extensions must identify the same member in either order.
                    if pending_longnames:
                        effective_path = attributes.get("path", pending_longnames[0])
                        if any(name != effective_path for name in pending_longnames):
                            raise ContentError(f"{path.name}: conflicting TAR pathname extensions")
                    pending_longnames = []
                    extensions = 0
                    if "size" in attributes:
                        value = attributes["size"]
                        if len(value) > 20 or not value.isascii() or not value.isdigit():
                            raise ContentError(f"{path.name}: invalid TAR PAX size")
                        size = int(value)
                    local_pax = {}
                    pending_local = False
                    pending_extension = False
                if size < 0:
                    raise ContentError(f"{path.name}: negative TAR payload size")
                total = _count_entry_size(path.name, info.name, size, total)
                if info.isdir() and size:
                    raise ContentError(f"{path.name}: nonempty TAR directory payload")
                if extension:
                    metadata += size
                    if metadata > MAX_ARCHIVE_METADATA_BYTES:
                        raise ContentError(f"{path.name}: TAR metadata exceeds the limit")
                    extensions += 1
                    if extensions > 8:
                        raise ContentError(f"{path.name}: too many consecutive TAR metadata headers")
                    # Metadata is parsed in memory, unlike product payloads.
                    # Normal PAX/GNU paths are tiny; cap metadata separately.
                    if size > 1024 * 1024:
                        raise ContentError(f"{path.name}: TAR extended metadata exceeds the limit")
                    data = _read_exact(handle, size)
                    if info.type in (tarfile.XHDTYPE, tarfile.XGLTYPE, tarfile.SOLARIS_XHDTYPE):
                        fields = _tar_pax_fields(data)
                        if "path" in fields:
                            pending_paths.append(fields["path"])
                        if info.type == tarfile.XGLTYPE:
                            # tarfile snapshots globals at each local header,
                            # then applies that snapshot after reading the
                            # member. Later changes would give the framing
                            # pass and inventory different sizes or paths.
                            if pending_local and any(global_pax.get(key) != value for key, value in fields.items()):
                                raise ContentError(f"{path.name}: global TAR PAX fields change while a local header is pending")
                            global_pax.update(fields)
                        else:
                            # An earlier local header reapplies its inherited
                            # globals too, not just its explicit overrides.
                            snapshot = global_pax | local_pax if pending_local else {}
                            if any(key in snapshot and snapshot[key] != value for key, value in fields.items()):
                                raise ContentError(f"{path.name}: conflicting local TAR PAX fields")
                            local_pax.update(fields)
                            pending_local = True
                    elif info.type == tarfile.GNUTYPE_LONGNAME:
                        longname = data.split(b"\0", 1)[0].decode("utf-8", "surrogateescape")
                        pending_paths.append(longname)
                        pending_longnames.append(longname)
                    pending_extension = True
                else:
                    remaining = size
                    while remaining:
                        remaining -= len(_read_exact(handle, min(remaining, 64 * 1024)))
                if any(_read_exact(handle, -size % 512)):
                    raise ContentError(f"{path.name}: nonzero TAR payload padding")
    except (OSError, EOFError, zlib.error) as exc:
        raise ContentError(f"{path.name}: invalid gzip TAR stream: {exc}") from exc


def _archive_head(path: Path) -> bytes:
    with path.open("rb") as handle:
        return handle.read(4)


def _require_zip_probe_bounds(path: Path) -> None:
    """Bound ZipFile's permissive directory probe, including embedded ZIP64."""
    with path.open("rb") as handle:
        # Match ZipFile's footer selection and concatenated-archive offsets;
        # the strict ZIP validator requires EOF framing that polyglots lack.
        end = zipfile._EndRecData(handle)
        if end is None:
            raise zipfile.BadZipFile("No ZIP ending")
        size = end[zipfile._ECD_SIZE]
        count = end[zipfile._ECD_ENTRIES_TOTAL]
        boundary = end[zipfile._ECD_LOCATION]
        if end[zipfile._ECD_SIGNATURE] == zipfile.stringEndArchive64:
            boundary -= zipfile.sizeEndCentDir64 + zipfile.sizeEndCentDir64Locator
        start = boundary - size
        if start < 0:
            # ZipFile rejects this before allocating. Incidental gzip bytes
            # can resemble a footer with an impossible directory extent.
            raise zipfile.BadZipFile("Bad offset for central directory")
        if size > MAX_ARCHIVE_METADATA_BYTES:
            raise ContentError(f"{path.name}: ZIP central metadata exceeds the limit")
        if count > MAX_ARCHIVE_ENTRIES:
            raise ContentError(f"{path.name}: {count} entries exceeds the {MAX_ARCHIVE_ENTRIES} limit")
        handle.seek(start)
        actual_count = 0
        while handle.tell() < boundary:
            actual_count += 1
            if actual_count > MAX_ARCHIVE_ENTRIES:
                raise ContentError(f"{path.name}: {actual_count} entries exceeds the {MAX_ARCHIVE_ENTRIES} limit")
            header = handle.read(min(46, boundary - handle.tell()))
            if len(header) != 46 or header[:4] != b"PK\x01\x02":
                raise zipfile.BadZipFile("Invalid ZIP central record")
            name_size, extra_size, comment_size = struct.unpack_from("<3H", header, 28)
            handle.seek(name_size + extra_size + comment_size, 1)


def require_archive_format(path: Path, platform: str, *, sdk: bool) -> str:
    """Refuse an archive whose bytes are not the platform's release format.

    The format is read from the data, not the name. Windows CLI archives are
    ZIP. Windows SDK artifacts keep the historical ``.tar.gz`` name and may be
    ZIP data (PowerShell) or a gzip tarball. Every other platform's archive is a
    gzip tarball: a ZIP there would carry no Unix modes, and the executable and
    Standalone host mode checks would have nothing to check.
    """
    head = _archive_head(path)
    is_zip = head.startswith(_ZIP_MAGIC)
    is_gzip = head.startswith(_GZIP_MAGIC)
    if platform.startswith("windows-"):
        allowed = is_zip or (sdk and is_gzip)
        expected = "ZIP or gzip tar" if sdk else "ZIP"
    else:
        allowed = is_gzip
        expected = "gzip tar"
    if not allowed:
        raise ContentError(
            f"{path.name}: {platform} release archive must be {expected} data, "
            f"found {head.hex() or 'an empty file'}"
        )
    if is_gzip:
        _require_single_gzip_member(path)
        # The EOCD probe alone matches incidental gzip bytes. A readable ZIP
        # directory, including one embedded in gzip metadata, is a polyglot.
        try:
            _require_zip_probe_bounds(path)
            with zipfile.ZipFile(path):
                pass
        except zipfile.BadZipFile:
            pass
        else:
            raise ContentError(f"{path.name}: gzip archive is also readable as a zip")
    # The one decision the archive reader then uses: it never re-detects.
    return "zip" if is_zip else "tar"


def cli_asset_name(platform: str) -> str:
    suffix = ".zip" if platform.startswith("windows-") else ".tar.gz"
    return f"pulp-{platform}{suffix}"


def sdk_asset_name(platform: str) -> str:
    return f"pulp-sdk-{platform}.tar.gz"


def release_asset_names(matrix: ProductMatrix) -> tuple[str, ...]:
    """Per-platform archive filenames the release publishes.

    Derived from the ACTIVE platform subset so the exact-asset contract and
    the build matrix can never disagree: both read the same field. Excludes
    appcast.xml and SHA256SUMS, which are platform-independent.
    """
    names: list[str] = []
    for platform in matrix.active_platforms:
        names.append(cli_asset_name(platform))
        names.append(sdk_asset_name(platform))
    return tuple(names)


def cli_binary_members(
    platform: str,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    version: str | None = None,
) -> frozenset[str]:
    suffix = ".exe" if platform.startswith("windows-") else ""
    stems, _resources = effective_cli_contract(matrix, version)
    members = {f"{stem}{suffix}" for stem in stems}
    if control_broker_required(platform, matrix, version):
        members.add(CONTROL_BROKER_CLI_MEMBER)
    if control_standalone_host_required(platform, matrix, version):
        members.add(CONTROL_STANDALONE_HOST_CLI_MEMBER)
    return frozenset(members)


def effective_cli_contract(
    matrix: ProductMatrix, version: str | None
) -> tuple[frozenset[str], frozenset[str]]:
    # The declarative matrix follows current main, while backfills validate the
    # payload that the requested tag could actually package.
    if version is not None:
        requested = version_tuple(version)
        import_design_floor = version_tuple(IMPORT_DESIGN_CLI_FLOOR)
        if requested < import_design_floor:
            return LEGACY_CLI_BINARY_STEMS, frozenset()
        if requested == import_design_floor:
            return (
                frozenset(PRE_DECLARATIVE_IMPORT_DESIGN_CLI_BINARY_STEMS),
                PRE_DECLARATIVE_IMPORT_DESIGN_COMMON_CLI_MEMBERS,
            )
    if matrix.cli_contract_declared:
        resources = matrix.common_cli_members
        if not materialized_binding_contract_required(matrix, version):
            resources = resources - {MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER}
        if version is not None and version_tuple(version) < version_tuple(matrix.illustrator_import_floor):
            resources = resources - {"import-design/illustrator_to_svg.py"}
        return matrix.cli_binary_stems, resources
    if version is not None:
        return (
            frozenset(PRE_DECLARATIVE_IMPORT_DESIGN_CLI_BINARY_STEMS),
            PRE_DECLARATIVE_IMPORT_DESIGN_COMMON_CLI_MEMBERS,
        )
    return LEGACY_CLI_BINARY_STEMS, frozenset()


def cli_runtime_member(platform: str) -> str:
    if platform.startswith("windows-"):
        return "wgpu_native.dll"
    return (
        "libwgpu_native.dylib"
        if platform.startswith("darwin-")
        else "libwgpu_native.so"
    )


def cli_runtime_source_path(member: str, source_root: Path) -> Path | None:
    """Map a shipped CLI importer runtime member to its source bytes.

    Native libraries and bundled Node are produced artifacts, so they have no
    source-file equivalent here. The browser capture modules and materialized
    binding contract are source-owned and must match the archive exactly.
    """
    if member.startswith("browser_capture/"):
        name = member.removeprefix("browser_capture/")
        if name in {"node", "node.exe", "node.LICENSE"}:
            return None
        return source_root / "tools" / "import-design" / "browser_capture" / name
    if member == MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER:
        return (
            source_root / "tools" / "import-design" / "jsx-runtime"
            / "materialized_binding_contract.mjs"
        )
    if member in {
        MATERIALIZED_SOURCE_EMITTER_CLI_MEMBER,
        MATERIALIZED_IDS_MAP_CLI_MEMBER,
    }:
        return (
            source_root / "tools" / "import-design" / "jsx-runtime"
            / member.removeprefix("jsx-runtime/")
        )
    if member == "import-design/illustrator_to_svg.py":
        return source_root / "tools" / "import-design" / "illustrator_to_svg.py"
    return None


def verify_cli_runtime_bytes(
    archive: Archive,
    expected_members: frozenset[str],
    source_root: Path,
) -> None:
    """Verify source-owned importer runtime bytes in a CLI archive."""
    for member in sorted(expected_members):
        source = cli_runtime_source_path(member, source_root)
        if source is None:
            continue
        if not source.is_file():
            raise ContentError(
                f"{archive.path.name}: CLI runtime source is missing: {source}"
            )
        expected = source.read_bytes()
        actual = archive.read(member, limit=256 * 1024 * 1024)
        expected_sha = hashlib.sha256(expected).hexdigest()
        actual_sha = hashlib.sha256(actual).hexdigest()
        if actual_sha != expected_sha:
            raise ContentError(
                f"{archive.path.name}: CLI runtime sha256 mismatch for {member}; "
                f"archive={actual_sha} source={expected_sha}"
            )


def cli_members(
    platform: str,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    version: str | None = None,
) -> frozenset[str]:
    _binaries, resources = effective_cli_contract(matrix, version)
    members = (
        cli_binary_members(platform, matrix, version)
        | resources
        | frozenset({cli_runtime_member(platform)})
    )
    members |= frozenset(matrix.platform_cli_members.get(platform_family(platform), ()))
    members |= frozenset(matrix.platform_cli_members.get(platform, ()))
    if version is not None and version_tuple(version) >= version_tuple(matrix.node_runtime_floor):
        node_name = "node.exe" if platform.startswith("windows-") else "node"
        members |= {
            f"browser_capture/{node_name}",
            "browser_capture/node.LICENSE",
        }
    if control_standalone_host_required(platform, matrix, version):
        members |= {CONTROL_STANDALONE_HOST_CLI_MANIFEST}
    if cli_ui_mode_required(platform, matrix, version):
        members |= {CLI_UI_MODE_MEMBER}
    return frozenset(members)


def sdk_import_design_runtime_members(
    platform: str,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    version: str | None = None,
) -> frozenset[str]:
    _binaries, resources = effective_cli_contract(matrix, version)
    prefix = "browser_capture/"
    members = {
        f"pulp-sdk/bin/browser_capture-v1/{member.removeprefix(prefix)}"
        for member in resources
        if member.startswith(prefix)
    }
    if (
        version is not None
        and version_tuple(version) >= version_tuple(matrix.node_runtime_floor)
    ):
        node_name = "node.exe" if platform.startswith("windows-") else "node"
        members.update({
            f"pulp-sdk/bin/browser_capture-v1/{node_name}",
            "pulp-sdk/bin/browser_capture-v1/node.LICENSE",
        })
    if materialized_binding_contract_required(matrix, version):
        members.update(
            "pulp-sdk/bin/" + member
            for member in resources
            if member.startswith("jsx-runtime/")
        )
    members.update(
        "pulp-sdk/bin/" + member
        for member in resources
        if member.startswith("import-design/")
    )
    return frozenset(members)


def sdk_binary_members(
    platform: str,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    version: str | None = None,
) -> frozenset[str]:
    suffix = ".exe" if platform.startswith("windows-") else ""
    names = {f"pulp-sdk/bin/{name}{suffix}" for name in ("pulp", "pulp-cpp", "pulp-mcp", "pulp-scan-worker")}
    if platform.startswith("darwin-"):
        names.update(
            {
                "pulp-sdk/bin/pulp-au-effect-ab",
                "pulp-sdk/bin/pulp-au-instrument-probe",
            }
        )
        if control_broker_required(platform, matrix, version):
            names.add(CONTROL_BROKER_SDK_MEMBER)
        if control_standalone_host_required(platform, matrix, version):
            names.add(CONTROL_STANDALONE_HOST_SDK_MEMBER)
    return frozenset(names)


def sdk_library_member(stem: str, platform: str) -> str:
    if platform.startswith("windows-"):
        return f"pulp-sdk/lib/{stem}.lib"
    return f"pulp-sdk/lib/lib{stem}.a"


def expected_pulp_libraries(
    platform: str, matrix: ProductMatrix, ui_from_vellum: bool = False
) -> frozenset[str]:
    expected = set(matrix.pulp_library_stems)
    expected.update(matrix.platform_library_stems.get(platform_family(platform), ()))
    expected.update(matrix.platform_library_stems.get(platform, ()))
    if ui_from_vellum:
        additions = matrix.ui_from_vellum_platform_library_stems
        expected.update(additions.get(platform_family(platform), ()))
        expected.update(additions.get(platform, ()))
        expected -= matrix.ui_from_vellum_absent_library_stems
    return frozenset(expected)


# Where the SDK installs the design importer's runtime.
SDK_IMPORTER_RUNTIME_PREFIXES = (
    "pulp-sdk/bin/browser_capture-v1/",
    "pulp-sdk/bin/jsx-runtime/",
    "pulp-sdk/bin/import-design/",
)
UI_FROM_VELLUM_IMPORTER_NOTE = (
    "design import in an SDK whose UI comes from Vellum belongs to Vellum's "
    "importer (Generous-Corp/vellum#917 to #922)"
)


def ui_from_vellum_forbidden_members(
    names: set[str], platform: str, matrix: ProductMatrix
) -> tuple[list[str], list[str]]:
    """(Pulp UI archives, importer members) an SDK whose UI comes from Vellum ships anyway."""
    folded = {fold_member_path(name) for name in names}
    ui_archives = sorted(
        sdk_library_member(stem, platform)
        for stem in matrix.ui_from_vellum_absent_library_stems
        if fold_member_path(sdk_library_member(stem, platform)) in folded
    )
    importer = fold_member_path(f"pulp-sdk/{importer_path(platform).as_posix()}")
    prefixes = tuple(fold_member_path(p) for p in SDK_IMPORTER_RUNTIME_PREFIXES)
    importer_members = sorted(
        name for name in folded if name == importer or name.startswith(prefixes)
    )
    return ui_archives, importer_members


def required_sdk_members(
    platform: str,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    version: str | None = None,
    ui_from_vellum: bool = False,
) -> frozenset[str]:
    required = set(matrix.common_sdk_members)
    required.update(matrix.platform_sdk_members.get(platform_family(platform), ()))
    required.update(matrix.platform_sdk_members.get(platform, ()))
    required.update(sdk_binary_members(platform, matrix, version))
    required.update(
        sdk_library_member(stem, platform)
        for stem in expected_pulp_libraries(platform, matrix, ui_from_vellum)
    )
    required.add(
        "pulp-sdk/lib/wgpu_native.dll"
        if platform.startswith("windows-")
        else (
            "pulp-sdk/lib/libwgpu_native.dylib"
            if platform.startswith("darwin-")
            else "pulp-sdk/lib/libwgpu_native.so"
        )
    )
    required.add(
        "pulp-sdk/lib/vst3-sdk.lib"
        if platform.startswith("windows-")
        else "pulp-sdk/lib/libvst3-sdk.a"
    )
    if sdk_license_texts_required(matrix, version):
        required |= {"pulp-sdk/NOTICE.md", "pulp-sdk/share/pulp/notices/notices.json",
                     "pulp-sdk/share/pulp/notices/licenses/vst3-sdk.txt"}
    if control_standalone_host_required(platform, matrix, version):
        required.add(CONTROL_STANDALONE_HOST_SDK_MANIFEST)
    if (
        version is not None
        and version_tuple(version) >= version_tuple(matrix.sdk_provenance_floor)
    ):
        required.update(
            {
                "pulp-sdk/sdk-provenance.json",
                "pulp-sdk/include/pulp/runtime/build_info.hpp",
            }
        )
    if (
        version is not None
        and version_tuple(version) >= version_tuple(matrix.capability_handoff_floor)
    ):
        required.update(
            {
                f"pulp-sdk/{HANDOFF_PATH.as_posix()}",
                f"pulp-sdk/{HANDOFF_SCHEMA_PATH.as_posix()}",
                f"pulp-sdk/{CAPABILITIES_PATH.as_posix()}",
                f"pulp-sdk/{CAPABILITIES_SCHEMA_PATH.as_posix()}",
            }
        )
        # An SDK whose UI comes from Vellum ships no Pulp design importer; its
        # handoff still binds the capability manifest above.
        if not ui_from_vellum:
            required.add(f"pulp-sdk/{importer_path(platform).as_posix()}")
            required.update(
                sdk_import_design_runtime_members(platform, matrix, version)
            )
    if (
        version is not None
        and version_tuple(version) >= version_tuple(matrix.gpu_health_contract_floor)
    ):
        required.add(
            "pulp-sdk/share/pulp/contracts/gpu-health-result-v1.schema.json"
        )
    if (
        version is not None
        and version_tuple(version) >= version_tuple(matrix.gpu_health_v2_contract_floor)
    ):
        required.add(
            "pulp-sdk/share/pulp/contracts/gpu-health-result-v2.schema.json"
        )
    if (
        version is not None
        and version_tuple(version) >= version_tuple(
            matrix.gpu_health_run_attestation_contract_floor
        )
    ):
        required.add(
            "pulp-sdk/share/pulp/contracts/"
            "gpu-health-run-attestation-v1.schema.json"
        )
    if (
        version is not None
        and version_tuple(version) >= version_tuple(
            matrix.gpu_health_run_attestation_verification_contract_floor
        )
    ):
        required.update(
            {
                "pulp-sdk/share/pulp/contracts/"
                "gpu-health-run-attestation-verification-v1.schema.json",
                "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
                "verify_gpu_health_run_attestation.py",
                "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
                "gpu_health_contract.py",
                "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
                "json_schema_lite.py",
            }
        )
    if (
        version is not None
        and version_tuple(version) >= version_tuple(matrix.gpu_probe_contract_floor)
    ):
        required.add(
            "pulp-sdk/share/pulp/contracts/gpu-probe-result-v1.schema.json"
        )
    if (
        version is not None
        and version_tuple(version) >= version_tuple(matrix.gpu_recipe_catalog_floor)
    ):
        required.update(
            {
                "pulp-sdk/share/pulp/gpu-recipes.yaml",
                "pulp-sdk/share/pulp/gpu-recipes.schema.json",
            }
        )
    if (
        version is not None
        and version_tuple(version) >= version_tuple(matrix.threejs_runtime_floor)
    ):
        required.update(THREEJS_RUNTIME_SDK_MEMBERS)
    if (
        version is not None
        and version_tuple(version) >=
        version_tuple(matrix.gpu_health_read_contract_floor)
    ):
        required.add(
            "pulp-sdk/share/pulp/contracts/gpu-health-read-result-v1.schema.json"
        )
    if (
        version is not None
        and version_tuple(version)
        >= version_tuple(matrix.gpu_dpr_experiment_contract_floor)
    ):
        required.add(
            "pulp-sdk/share/pulp/contracts/gpu-dpr-experiment-v1.schema.json"
        )
    if (
        version is not None
        and version_tuple(version)
        >= version_tuple(matrix.gpu_dpr_experiment_v2_contract_floor)
    ):
        required.update({
            "pulp-sdk/share/pulp/contracts/gpu-dpr-corpus-v2-template.json",
            "pulp-sdk/share/pulp/contracts/gpu-dpr-experiment-v2.schema.json",
            "pulp-sdk/share/pulp/contracts/gpu-dpr-live-verification-v1.schema.json",
            "pulp-sdk/share/pulp/contracts/gpu-vellum-package-terminal-v1.schema.json",
        })
    if (
        version is not None
        and version_tuple(version)
        >= version_tuple(matrix.gpu_trace_human_review_contract_floor)
    ):
        required.add(
            "pulp-sdk/share/pulp/contracts/"
            "gpu-trace-human-review-v1.schema.json"
        )
    return frozenset(required)


def library_inventory_mismatch(
    folded_names: frozenset[str] | set[str], platform: str, expected_stems
) -> tuple[list[str], list[str]]:
    """(missing, stale) library stems. Both sides are folded: the observed
    paths are, so a stem the matrix spells in mixed case must be too, or an
    archive that holds it reads as both missing and stale."""
    actual = installed_pulp_libraries(set(folded_names), platform)
    prefix = "pulp-sdk/lib/" if platform.startswith("windows-") else "pulp-sdk/lib/lib"
    extension_length = 4 if platform.startswith("windows-") else 2
    expected = {
        fold_member_path(sdk_library_member(stem, platform))[len(prefix):-extension_length]
        for stem in expected_stems
    }
    return sorted(expected - actual), sorted(actual - expected)


def installed_pulp_libraries(names: set[str], platform: str) -> set[str]:
    prefix = "pulp-sdk/lib/"
    result: set[str] = set()
    for name in names:
        if not name.startswith(prefix):
            continue
        leaf = name.removeprefix(prefix)
        if "/" in leaf:
            continue
        if platform.startswith("windows-"):
            if leaf.startswith("pulp-") and leaf.endswith(".lib"):
                result.add(leaf[:-4])
        elif leaf.startswith("libpulp-") and leaf.endswith(".a"):
            result.add(leaf[len("lib") : -2])
    return result


def require_windows_member_paths(archive: Archive, platform: str) -> None:
    if not platform.startswith("windows-"):
        return
    for names in (archive.entry_modes, archive.stored_paths):
        for name in names:
            try:
                windows_entry_path(name)
            except ContentError as exc:
                raise ContentError(f"{archive.path.name}: unsafe Windows archive member path: {name!r}: {exc}") from exc


def require_product_access(
    archive: Archive, platform: str, required: frozenset[str], *, readable: bool = False
) -> None:
    if platform.startswith("windows-") or not archive.preserves_modes:
        return
    ancestors = {
        "/".join(parts[:depth])
        for name in required
        for parts in [name.split("/")]
        for depth in range(1, len(parts))
    }
    # An explicit parent can differ in case or normalization on the target
    # filesystem; it still governs access to the product beneath it.
    modes = {fold_member_path(name): mode for name, mode in archive.entry_modes.items()}
    inaccessible = sorted(
        name for name in ancestors
        if fold_member_path(name) in modes and not modes[fold_member_path(name)] & 0o100
    )
    if inaccessible:
        raise ContentError(f"{archive.path.name}: required product directory(s) lack owner search permission: {inaccessible}")
    if readable:
        unreadable = sorted(name for name in required if not archive.members[name].mode & 0o400)
        if unreadable:
            raise ContentError(f"{archive.path.name}: required product file(s) lack owner read permission: {unreadable}")


def require_member_modes(archive: Archive, platform: str) -> None:
    """No member carries a setuid, setgid or sticky bit, and on Unix platforms
    none is group- or world-writable. Windows archives record 0o777 for
    everything (Windows has no such bits), so only the special bits apply."""
    special = sorted(name for name, mode in archive.entry_modes.items() if mode & 0o7000)
    if special:
        raise ContentError(
            f"{archive.path.name}: member(s) with a setuid, setgid or sticky bit: {special[:10]}"
        )
    if not platform.startswith("windows-"):
        writable = sorted(name for name, mode in archive.entry_modes.items() if mode & 0o022)
        if writable:
            raise ContentError(
                f"{archive.path.name}: group- or world-writable member(s): {writable[:10]}"
            )


_MACHO_MAGICS = {0xFEEDFACE, 0xFEEDFACF, 0xCEFAEDFE, 0xCFFAEDFE}
_MACHO_FAT_MAGICS = {0xCAFEBABE, 0xCAFEBABF, 0xBEBAFECA, 0xBFBAFECA}
_LC_RPATH = 0x1C | 0x80000000
_LC_DYLIB_COMMANDS = {0xC, 0x8000001F, 0x80000023, 0x20}
_LC_WEAK_DYLIB = 0x80000018


def _macho_load_paths(data: bytes) -> list[tuple[set[str], set[str]]]:
    """Read dylib and rpath load commands without executing the Mach-O."""

    def slice_paths(offset: int) -> tuple[set[str], set[str]]:
        if offset + 4 > len(data):
            raise ContentError("truncated Mach-O header")
        magic = struct.unpack_from("<I", data, offset)[0]
        if magic not in _MACHO_MAGICS:
            return set(), set()
        is64 = magic in (0xFEEDFACF, 0xCFFAEDFE)
        endian = "<" if magic in (0xFEEDFACE, 0xFEEDFACF) else ">"
        header_size = 32 if is64 else 28
        if offset + header_size > len(data):
            raise ContentError("truncated Mach-O header")
        _, _, _, _, ncmds, sizeofcmds, _ = struct.unpack_from(
            endian + ("IIIIIII" if is64 else "IIIIIII"), data, offset
        )
        cursor = offset + header_size
        end = cursor + sizeofcmds
        if end > len(data):
            raise ContentError("truncated Mach-O load commands")
        deps: set[str] = set()
        rpaths: set[str] = set()
        for _ in range(ncmds):
            if cursor + 8 > end:
                raise ContentError("truncated Mach-O load command")
            cmd, cmdsize = struct.unpack_from(endian + "II", data, cursor)
            if cmdsize < 8 or cursor + cmdsize > end:
                raise ContentError("malformed Mach-O load command")
            if cmd in _LC_DYLIB_COMMANDS or cmd == _LC_RPATH:
                if cmdsize < 12:
                    raise ContentError("malformed Mach-O path command")
                name_offset = struct.unpack_from(endian + "I", data, cursor + 8)[0]
                start = cursor + name_offset
                if not cursor <= start < cursor + cmdsize:
                    raise ContentError("malformed Mach-O path command")
                finish = data.find(b"\0", start, cursor + cmdsize)
                if finish < 0:
                    raise ContentError("unterminated Mach-O path command")
                value = data[start:finish].decode("utf-8", "replace")
                (rpaths if cmd == _LC_RPATH else deps).add(value)
            cursor += cmdsize
        return deps, rpaths

    magic = struct.unpack_from(">I", data, 0)[0] if len(data) >= 4 else 0
    if magic in _MACHO_FAT_MAGICS:
        endian = ">" if magic in (0xCAFEBABE, 0xCAFEBABF) else "<"
        is64 = magic in (0xCAFEBABF, 0xBFBAFECA)
        if len(data) < 8:
            raise ContentError("truncated Mach-O fat header")
        count = struct.unpack_from(endian + "I", data, 4)[0]
        entry_size = 32 if is64 else 20
        slices = []
        for index in range(min(count, 64)):
            at = 8 + index * entry_size
            if at + entry_size > len(data):
                raise ContentError("truncated Mach-O fat header")
            offset = struct.unpack_from(endian + ("Q" if is64 else "I"), data, at + 8)[0]
            if offset >= len(data):
                raise ContentError("truncated Mach-O fat slice")
            slices.append(slice_paths(offset))
        if count > 64:
            raise ContentError("too many Mach-O fat slices")
        return slices
    if magic in _MACHO_MAGICS:
        return [slice_paths(0)]
    return []


def require_sdk_rpath_closure(archive: Archive, platform: str) -> None:
    """Ensure every SDK executable and its bundled @rpath dylib closure is in-tree."""
    if not platform.startswith("darwin-"):
        return
    names = set(archive.members)
    roots = sorted(name for name in names if name.startswith(("pulp-sdk/bin/", "pulp-sdk/libexec/")))
    pending = [(member, member, ()) for member in roots]
    seen = set()
    failures = []
    while pending:
        member, executable, inherited = pending.pop()
        if (member, executable, inherited) in seen:
            continue
        seen.add((member, executable, inherited))
        slices = _macho_load_paths(archive.read(member, limit=256 * 1024 * 1024))
        for deps, own_rpaths in slices:
            rpaths = inherited + tuple(sorted(own_rpaths))
            for dep in sorted(dep for dep in deps if dep.startswith("@rpath/")):
                library = dep.removeprefix("@rpath/")
                resolved = None
                for rpath in rpaths:
                    if rpath.startswith("@executable_path/"):
                        base = PurePosixPath(executable).parent / rpath.split("/", 1)[1]
                    elif rpath.startswith("@loader_path/"):
                        base = PurePosixPath(member).parent / rpath.split("/", 1)[1]
                    else:
                        continue
                    candidate = posixpath.normpath(str(PurePosixPath(base, library)))
                    if candidate in names:
                        resolved = candidate
                        break
                if resolved is None:
                    failures.append(
                        f"{archive.path.name}:{member}: {dep} has no rpath resolving inside the archive"
                    )
                    continue
                if resolved.endswith(".dylib"):
                    pending.append((resolved, executable, rpaths))
    if failures:
        raise ContentError("\n".join(failures))


def bundled_runtime_members(expected: frozenset[str] | set[str]) -> frozenset[str]:
    """The bundled Node runtimes among an archive's required members; they ship
    as executables, so they take the same mode checks as the product binaries."""
    return frozenset(
        name for name in expected
        if name.endswith(("browser_capture/node", "browser_capture-v1/node"))
    )


def sdk_executable_members(
    platform: str, matrix: ProductMatrix, version: str, present: set[str]
) -> frozenset[str]:
    importer = f"pulp-sdk/{importer_path(platform).as_posix()}"
    return sdk_binary_members(platform, matrix, version) | (present & {importer})


def darwin_native_members(archive: Archive) -> frozenset[str]:
    """Find native payloads regardless of name, mode or version requirements.

    This selects inputs for codesign, which validates the binaries. Universal
    static archives contain only ar slices and do not carry code signatures.
    """
    thin_magic = {b"\xfe\xed\xfa\xce", b"\xce\xfa\xed\xfe", b"\xfe\xed\xfa\xcf", b"\xcf\xfa\xed\xfe"}
    fat_formats = {
        b"\xca\xfe\xba\xbe": ">IIIII", b"\xbe\xba\xfe\xca": "<IIIII",
        b"\xca\xfe\xba\xbf": ">IIQQII", b"\xbf\xba\xfe\xca": "<IIQQII",
    }
    members = set()
    for name in archive.members:
        if name.casefold().endswith(".dylib"):
            members.add(name)
            continue
        with archive.open_member(name) as handle:
            magic = handle.read(4)
            if magic in thin_magic:
                members.add(name)
            elif magic in fat_formats:
                members.add(name)
                record = fat_formats[magic]
                count_bytes = handle.read(4)
                if len(count_bytes) != 4:
                    continue
                count = int.from_bytes(count_bytes, "big" if record[0] == ">" else "little")
                # Bound the static-archive exception; other fat inputs must
                # still pass codesign, including truncated or malformed ones.
                if not 0 < count <= 64:
                    continue
                table_size = count * struct.calcsize(record)
                table = handle.read(table_size)
                if len(table) != table_size:
                    continue
                for _cpu, _subtype, offset, size, *_rest in struct.iter_unpack(record, table):
                    if offset < 8 + table_size or size < 8:
                        break
                    handle.seek(offset)
                    if handle.read(8) != b"!<arch>\n":
                        break
                else:
                    members.remove(name)
    return frozenset(members)


def require_executable(archive: Archive, names: frozenset[str]) -> None:
    # ZIPs created by Compress-Archive do not retain POSIX modes; Windows has no
    # executable bit contract. Unix tarballs do, and installers rely on it.
    if not archive.preserves_modes:
        return
    bad = sorted(name for name in names if archive.members[name].mode & 0o100 == 0)
    if bad:
        raise ContentError(f"{archive.path.name}: non-executable shipped binary(s): {bad}")
    special = sorted(name for name in names if archive.members[name].mode & 0o7000)
    if special:
        raise ContentError(
            f"{archive.path.name}: shipped binary(s) with a setuid, setgid or sticky bit: {special}"
        )


def require_mode(archive: Archive, name: str, expected: int) -> None:
    if not archive.preserves_modes:
        return
    actual = archive.members[name].mode
    if actual != expected:
        raise ContentError(
            f"{archive.path.name}: {name} mode is {actual:#o}, expected {expected:#o}"
        )


def _control_registry_digest() -> str:
    checkout = Path(os.environ.get("GITHUB_WORKSPACE", Path.cwd()))
    path = checkout / "inspect/include/pulp/inspect/control_registry_digest.inc"
    try:
        contents = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise ContentError(f"could not read frozen control registry digest: {exc}") from exc
    match = re.search(r'"([0-9a-f]{64})"', contents)
    if match is None:
        raise ContentError(f"invalid frozen control registry digest: {path}")
    return match.group(1)


def _load_notice_helper(checkout: Path, name: str):
    path = checkout / "tools/deps" / f"{name}.py"
    if not path.is_file():
        raise ContentError(f"could not load {name}.py from {path}: file is missing")
    try:
        spec = importlib.util.spec_from_file_location(f"_release_{name}", path)
        if spec is None or spec.loader is None:
            raise ContentError(f"could not load {name}.py from {path}: no source loader")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    except (OSError, ImportError, SyntaxError) as exc:
        raise ContentError(f"could not load {name}.py from {path}: {exc}") from exc
    return module


def _notice_checkout(source_root: Path | None) -> Path:
    if source_root is not None:
        return source_root.resolve()
    script = Path(__file__).resolve()
    if script.parent.name == "scripts" and script.parent.parent.name == "tools":
        return script.parents[2]
    workspace = os.environ.get("GITHUB_WORKSPACE")
    if not workspace:
        raise ContentError("relocated SDK notice verifier needs --source-dir or GITHUB_WORKSPACE")
    return Path(workspace).resolve()


def _vellum_notice_members(archive: Archive, checkout: Path, platform: str
                           ) -> tuple[set[str], bytes]:
    namespace = "pulp-sdk/share/pulp/vellum-sdk/"
    if not any(name.startswith(namespace) for name in archive.folded_names):
        return set(), b""
    receipt = "pulp-sdk/share/pulp/vellum-sdk-manifest.txt"
    lock = json.loads((checkout / "pulp.lock").read_bytes(),
                      object_pairs_hook=_object_without_duplicate_keys)["vellum"]
    pin = lock["sdk"][platform]
    root = namespace + lock["tag"].removeprefix("v") + "/"
    payload = archive.read(receipt)
    require_product_access(archive, platform, frozenset({receipt}), readable=True)
    if hashlib.sha256(payload).hexdigest() != pin["manifest_digest"]:
        raise ContentError(f"{receipt} differs from the release lock")
    header, _, rows = payload.decode().partition("\n")
    if header != f"pulp.vellum-sdk-manifest.v3\t{pin['digest']}":
        raise ContentError(f"invalid Vellum inventory header in {receipt}")
    covered = set()
    notices = {}
    for row in rows.splitlines():
        kind, recorded, relative = row.split("\t")
        member = root + relative
        covered.add(fold_member_path(member))
        path = PurePosixPath(relative)
        if kind in {"file", "exec"} and (
            "licenses" in path.parts
            or re.fullmatch(r"(?:licen[cs]e|notices?|copyright)(?:[.-].*)?", path.name, re.I)
        ):
            notices[member] = recorded
    notice = root + "sdk/share/doc/Vellum/NOTICE.md"
    if notice not in notices or len(notices) > 128:
        raise ContentError(f"{receipt} omits the Vellum NOTICE or exceeds the notice count limit")
    remaining = 4 * 1024 * 1024
    overview = b""
    for member, recorded in notices.items():
        text = archive.read(member, limit=min(remaining, 1024 * 1024))
        remaining -= len(text)
        if hashlib.sha256(text).hexdigest() != recorded:
            raise ContentError(f"{member} differs from the pinned Vellum notice")
        if member == notice:
            overview = text.decode().strip().encode()
    require_product_access(archive, platform, frozenset(notices), readable=True)
    return covered, overview


def verify_sdk_notices(archive: Archive, checkout: Path, platform: str, version: str,
                       first_party: set[str]) -> None:
    helper = _load_notice_helper(checkout, "license_texts")
    generator = _load_notice_helper(checkout, "notices")
    manifest = helper.NOTICES + "notices.json"
    notice = "pulp-sdk/NOTICE.md"
    try:
        source_notice = (checkout / "NOTICE.md").read_text(encoding="utf-8")
        deps = json.loads((checkout / "tools/deps/manifest.json").read_bytes(),
                          object_pairs_hook=_object_without_duplicate_keys)["dependencies"]
        expected, texts, errors = generator.build_manifest(
            deps, generator.notice_sections(source_notice), version, checkout
        )
        if errors:
            raise ContentError(f"cannot derive SDK notices: {errors}")
        entries = expected["entries"]
        names = [entry["name"].casefold() for entry in entries]
        paths = [entry["license_text"] for entry in entries]
        targets = [
            (entry["name"].casefold(), target.casefold())
            for entry in entries
            for target in entry["required_by"]
        ]
        if (len(entries) > 128 or len(texts) != len(entries)
                or len(set(names)) != len(names)
                or len(set(paths)) != len(paths)
                or len(set(targets)) != len(targets)):
            raise ContentError("SDK notice source has too many entries or duplicate identities")
        if sum(len(text.encode()) for text in texts.values()) > 1024 * 1024:
            raise ContentError("SDK notice texts exceed total read limit")
        actual = json.loads(archive.read(manifest, limit=64 * 1024),
                            object_pairs_hook=_object_without_duplicate_keys)
        if actual != expected:
            raise ContentError(f"{manifest} differs from the release checkout")
        covered, vellum_notice = _vellum_notice_members(archive, checkout, platform)
        expected_notice = source_notice.encode()
        if vellum_notice:
            if not expected_notice.endswith(b"\n"):
                expected_notice += b"\n"
            expected_notice += b"\n## Vellum SDK\n\n" + vellum_notice + b"\n"
        if archive.read(notice).replace(b"\r\n", b"\n") != expected_notice:
            raise ContentError(f"{notice} differs from the release checkout")
        required = frozenset(helper.NOTICES + path for path in texts)
        if missing := required - archive.members.keys():
            raise ContentError(f"missing notice member(s): {sorted(missing)}")
        require_product_access(archive, platform, required, readable=True)
        for entry in entries:
            text = texts[entry["license_text"]]
            member = helper.NOTICES + entry["license_text"]
            encoded = text.encode()
            require_product_access(archive, platform, frozenset({member}), readable=True)
            if archive.read(member, limit=len(encoded)) != encoded:
                raise ContentError(f"{member} differs from the release checkout")
            if problems := helper.missing_licenses(entry["license"], text, source_notice):
                declared, *differences = problems
                detail = f" ({'; '.join(differences)})" if differences else ""
                raise ContentError(f"{member} lacks its declared {declared} text{detail}")
        unknown = next(helper.uncovered_libraries(
            archive.folded_names - covered, first_party, platform, entries
        ), None)
        if unknown is not None:
            raise ContentError(f"{unknown}: no trusted license attribution for this library")
    except (ContentError, KeyError, OSError, TypeError, ValueError, RecursionError) as exc:
        raise ContentError(f"{archive.path.name}: incomplete license texts: {exc}") from exc


def _canonical_standalone_manifest(document: dict[str, object]) -> bytes:
    capabilities = ", ".join(
        json.dumps(value) for value in document["capabilities"]
    )
    permission_terms = ", ".join(
        json.dumps(value) for value in document["permission_terms"]
    )
    return (
        "{\n"
        f'  "schema": {json.dumps(document["schema"])},\n'
        f'  "schema_version": {document["schema_version"]},\n'
        f'  "profile": {json.dumps(document["profile"])},\n'
        f'  "target": {json.dumps(document["target"])},\n'
        f'  "product_name": {json.dumps(document["product_name"])},\n'
        f'  "bundle_id": {json.dumps(document["bundle_id"])},\n'
        f'  "build_id": {json.dumps(document["build_id"])},\n'
        f'  "registry_digest": {json.dumps(document["registry_digest"])},\n'
        f'  "endpoint_included": {str(document["endpoint_included"]).lower()},\n'
        "  \"unsafe_runtime_eval_acknowledged\": "
        f'{str(document["unsafe_runtime_eval_acknowledged"]).lower()},\n'
        f'  "permission_terms": [{permission_terms}],\n'
        f'  "capabilities": [{capabilities}]\n'
        "}\n"
    ).encode()


def verify_control_standalone_host(
    archive: Archive,
    host_member: str,
    manifest_member: str,
    expected_registry_digest: str | None = None,
    *,
    ui_from_vellum: bool = False,
) -> None:
    manifest_bytes = archive.read(manifest_member, limit=64 * 1024)
    try:
        document = json.loads(manifest_bytes.decode("utf-8"))
    except (json.JSONDecodeError, UnicodeDecodeError) as exc:
        raise ContentError(
            f"{archive.path.name}: invalid Standalone host manifest: {exc}"
        ) from exc
    if not isinstance(document, dict):
        raise ContentError(
            f"{archive.path.name}: Standalone host manifest root must be an object"
        )
    fields = frozenset(document)
    if fields != CONTROL_STANDALONE_HOST_MANIFEST_FIELDS:
        raise ContentError(
            f"{archive.path.name}: Standalone host manifest field mismatch; "
            f"missing={sorted(CONTROL_STANDALONE_HOST_MANIFEST_FIELDS - fields)}, "
            f"unexpected={sorted(fields - CONTROL_STANDALONE_HOST_MANIFEST_FIELDS)}"
        )
    expected = {
        "schema": "dev.pulp.control/artifact-manifest@1",
        "schema_version": 1,
        "profile": "developer-local",
        "target": "pulp-control-standalone-host",
        "product_name": "Pulp Control Standalone Host",
        "bundle_id": "dev.pulp.control-standalone-host",
        "registry_digest": expected_registry_digest or _control_registry_digest(),
        "endpoint_included": True,
        "unsafe_runtime_eval_acknowledged": False,
        "permission_terms": list(CONTROL_MANIFEST_PERMISSION_TERMS),
    }
    mismatches = {
        key: (document.get(key), value)
        for key, value in expected.items()
        if document.get(key) != value or type(document.get(key)) is not type(value)
    }
    # capabilities are validated apart from the uniform comparison above because
    # more than one set is legitimate: a GPU-disabled build declares the base
    # operations; a GPU-enabled build declares those plus the GPU health probe,
    # or, where the UI comes from Vellum, plus session control and a parameter
    # gesture. Which of the last two is accepted follows the UI mode the caller
    # resolved for this archive: the SDK's own mode for the SDK's host, and for
    # the CLI's host the CLI's record (or Pulp's own UI below the floor). So a
    # contract host cannot ship in a build with Pulp's own UI or the reverse.
    accepted = control_standalone_host_capability_sets(ui_from_vellum)
    capabilities = document.get("capabilities")
    if not isinstance(capabilities, list) or tuple(capabilities) not in accepted:
        mismatches["capabilities"] = (
            capabilities,
            "one of " + repr([list(entry) for entry in accepted]),
        )
    build_id = document.get("build_id")
    if not isinstance(build_id, str) or not re.fullmatch(r"build:[0-9a-f]{32}", build_id):
        mismatches["build_id"] = (build_id, "build: followed by 32 lowercase hex digits")
    if mismatches:
        raise ContentError(
            f"{archive.path.name}: invalid Standalone host manifest contract: {mismatches}"
        )
    if manifest_bytes != _canonical_standalone_manifest(document):
        raise ContentError(
            f"{archive.path.name}: Standalone host manifest is not canonical"
        )

    host_bytes = archive.read(host_member, limit=512 * 1024 * 1024)
    digest = hashlib.sha256(manifest_bytes).hexdigest().encode()
    # The host must carry the marker of every capability its manifest
    # declares; the capability check above has already limited them to the
    # accepted sets, every member of which this table names.
    markers = (
        b"PULP_STANDALONE_COMPONENT_V1",
        b"PULP_INSPECT_SHIPPING_MANIFEST_V1",
        b"PULP_CONTROL_PROFILE_DEVELOPER_LOCAL_V1",
        b"PULP_CONTROL_MANIFEST_SHA256_" + digest + b"_V1",
    ) + tuple(
        CONTROL_STANDALONE_HOST_CAPABILITY_MARKERS[capability].encode()
        for capability in capabilities
    )
    missing_markers = [marker.decode() for marker in markers if marker not in host_bytes]
    if missing_markers:
        raise ContentError(
            f"{archive.path.name}: Standalone host/manifest binding mismatch; "
            f"missing markers={missing_markers}"
        )


def verify_cli_archive(
    path: Path,
    platform: str,
    version: str,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    expected_registry_digest: str | None = None,
    source_root: Path | None = None,
    *,
    ui_from_vellum: bool = False,
    _archive: Archive | None = None,
) -> None:
    context = nullcontext(_archive) if _archive is not None else Archive(
        path, require_archive_format(path, platform, sdk=False)
    )
    with context as archive:
        require_windows_member_paths(archive, platform)
        require_member_modes(archive, platform)
        expected = cli_members(platform, matrix, version)
        actual = set(archive.members)
        # A backfill can use a newer packager than its source version.
        mode_required = cli_ui_mode_required(platform, matrix, version)
        optional = set() if mode_required else {CLI_UI_MODE_MEMBER}
        missing = sorted(expected - actual)
        unexpected = sorted(actual - expected - optional)
        if missing or unexpected:
            raise ContentError(
                f"{path.name}: CLI product matrix mismatch; missing={missing}, "
                f"unexpected={unexpected}"
            )
        require_product_access(archive, platform, expected, readable=True)
        if source_root is not None:
            verify_cli_runtime_bytes(archive, expected, source_root)
        if not platform.startswith("windows-"):
            require_executable(
                archive,
                cli_binary_members(platform, matrix, version)
                | bundled_runtime_members(expected),
            )
        # From the floor on, the CLI records the mode its own build used and
        # its host is judged by that; before it, by the mode the caller passes.
        if CLI_UI_MODE_MEMBER in actual:
            recorded_ui_from_vellum = cli_recorded_ui_from_vellum(archive)
            if mode_required:
                ui_from_vellum = recorded_ui_from_vellum
        if control_standalone_host_required(platform, matrix, version):
            require_mode(archive, CONTROL_STANDALONE_HOST_CLI_MEMBER, 0o700)
            require_mode(archive, CONTROL_STANDALONE_HOST_CLI_MANIFEST, 0o600)
            verify_control_standalone_host(
                archive,
                CONTROL_STANDALONE_HOST_CLI_MEMBER,
                CONTROL_STANDALONE_HOST_CLI_MANIFEST,
                expected_registry_digest,
                ui_from_vellum=ui_from_vellum,
            )


def verify_sdk_archive(
    path: Path,
    platform: str,
    version: str,
    source_sha: str,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    expected_registry_digest: str | None = None,
    *,
    source_root: Path | None = None,
    _archive: Archive | None = None,
) -> None:
    context = nullcontext(_archive) if _archive is not None else Archive(
        path, require_archive_format(path, platform, sdk=True)
    )
    with context as archive:
        require_windows_member_paths(archive, platform)
        require_member_modes(archive, platform)
        names = set(archive.members)
        # Denylists compare folded paths, so a case or normalization variant of
        # a forbidden member is still found.
        if archive.has_folded(VELLUM_D15_DEVELOPMENT_RUNTIME_MEMBER):
            raise ContentError(
                f"{path.name}: development-only Vellum D15 runtime is in a "
                "production SDK release archive"
            )
        ui_from_vellum = sdk_ui_from_vellum(archive)
        required = required_sdk_members(platform, matrix, version, ui_from_vellum)
        missing = sorted(required - names)
        if missing:
            raise ContentError(f"{path.name}: missing SDK product(s): {missing}")
        require_product_access(archive, platform, required, readable=True)
        if ui_from_vellum:
            ui_archives, importer_members = ui_from_vellum_forbidden_members(
                set(archive.folded_names), platform, matrix
            )
            if ui_archives:
                raise ContentError(
                    f"{path.name}: an SDK whose UI comes from Vellum must not ship "
                    f"Pulp's own UI archives: {ui_archives}"
                )
            if importer_members:
                raise ContentError(
                    f"{path.name}: an SDK whose UI comes from Vellum must not ship "
                    f"Pulp's design importer ({UI_FROM_VELLUM_IMPORTER_NOTE}): "
                    f"{importer_members}"
                )
        if version_tuple(version) >= version_tuple(matrix.gpu_recipe_catalog_floor):
            if set(matrix.gpu_recipe_catalog_sha256) != set(GPU_RECIPE_CATALOG_MEMBERS):
                raise ContentError("GPU recipe catalog digests are missing from the product matrix")
            for member in GPU_RECIPE_CATALOG_MEMBERS:
                actual = hashlib.sha256(archive.read(member)).hexdigest()
                if actual != matrix.gpu_recipe_catalog_sha256[member]:
                    raise ContentError(
                        f"{path.name}: {member} differs from the selected release catalog digest"
                    )
        if (
            archive.has_folded(CONTROL_BROKER_SDK_MEMBER)
            and not control_broker_required(platform, matrix, version)
        ):
            raise ContentError(
                f"{path.name}: stale pre-floor SDK product: "
                f"{CONTROL_BROKER_SDK_MEMBER}"
            )
        stale_standalone_host = {
            member
            for member in (CONTROL_STANDALONE_HOST_SDK_MEMBER, CONTROL_STANDALONE_HOST_SDK_MANIFEST)
            if archive.has_folded(member)
        }
        if stale_standalone_host and not control_standalone_host_required(
            platform, matrix, version
        ):
            raise ContentError(
                f"{path.name}: stale pre-floor SDK product(s): "
                f"{sorted(stale_standalone_host)}"
            )

        missing_libraries, stale_libraries = library_inventory_mismatch(
            archive.folded_names, platform,
            expected_pulp_libraries(platform, matrix, ui_from_vellum),
        )
        if missing_libraries or stale_libraries:
            raise ContentError(
                f"{path.name}: Pulp library target matrix mismatch; "
                f"missing={missing_libraries}, stale_or_unexpected={stale_libraries}"
            )

        build_type = archive.read("pulp-sdk/sdk_build_type.txt").decode("utf-8").strip()
        if build_type != "Release":
            raise ContentError(f"{path.name}: sdk_build_type.txt is {build_type!r}, expected 'Release'")
        archived_version = archive.read("pulp-sdk/version.txt").decode("utf-8").strip()
        if archived_version != version:
            raise ContentError(
                f"{path.name}: version.txt is {archived_version!r}, expected {version!r}"
            )
        if version_tuple(version) >= version_tuple(matrix.sdk_provenance_floor):
            provenance_member = "pulp-sdk/sdk-provenance.json"
            if (
                archive.preserves_modes
                and archive.members[provenance_member].mode & 0o004 == 0
            ):
                raise ContentError(
                    f"{path.name}: {provenance_member} is not world-readable"
                )
            try:
                provenance = json.loads(
                    archive.read(provenance_member).decode("utf-8")
                )
            except (json.JSONDecodeError, UnicodeDecodeError) as exc:
                raise ContentError(
                    f"{path.name}: sdk-provenance.json is invalid: {exc}"
                ) from exc
            expected_features = {
                "audio_probes": False,
                "inspector": version_tuple(version)
                >= version_tuple(matrix.inspector_sdk_floor),
            }
            # `tracing` is newer than the oldest release archives in the wild, so
            # its absence is not a failure: archives minted before it existed came
            # from a pipeline that never enabled tracing. Its presence, however,
            # is binding — a release archive may not carry a traced build.
            archived_features = provenance.get("features")
            if isinstance(archived_features, dict) and "tracing" in archived_features:
                expected_features["tracing"] = False
            # `bridge_exec` follows the same rule: absent in archives minted
            # before the key existed, and binding (must be false) when present.
            if isinstance(archived_features, dict) and "bridge_exec" in archived_features:
                expected_features["bridge_exec"] = False
            expected = {
                "schema": "pulp.sdk-provenance.v1",
                "kind": "release",
                "profile": "official-release",
                "distribution_eligible": True,
                "sdk_version": version,
                "source_git_ref": f"v{version}",
                "source_git_sha": source_sha,
                "source_git_dirty": False,
                "platform": platform,
                "build_type": "Release",
                "features": expected_features,
            }
            # `ui_from_vellum` is newer than the marker: an archive minted
            # before it describes Pulp's own UI. When present, and always for
            # an SDK whose UI comes from Vellum, it must match PulpConfig.cmake.
            if ui_from_vellum or "ui_from_vellum" in provenance:
                expected["ui_from_vellum"] = ui_from_vellum
            # `build_profile` (the PULP_PROFILE the SDK was configured under)
            # is absent from archives minted before the profile existed and
            # binding when present: a release archive can only come from a
            # release-profile configure.
            if "build_profile" in provenance:
                expected["build_profile"] = "release"
            mismatches = {
                key: (provenance.get(key), value)
                for key, value in expected.items()
                if provenance.get(key) != value
            }
            marker_source_sha = provenance.get("source_git_sha")
            if not isinstance(marker_source_sha, str) or not re.fullmatch(
                r"[0-9a-f]{40}", marker_source_sha
            ):
                mismatches["source_git_sha"] = (
                    marker_source_sha,
                    "40 lowercase hex characters",
                )
            if mismatches:
                raise ContentError(
                    f"{path.name}: unsafe SDK provenance contract: {mismatches}"
                )
            build_info_member = "pulp-sdk/include/pulp/runtime/build_info.hpp"
            try:
                verify_build_info_text(
                    archive.read(build_info_member).decode("utf-8"),
                    expected_version=version,
                    expected_source_sha=source_sha,
                )
            except (ProvenanceError, UnicodeDecodeError) as exc:
                raise ContentError(
                    f"{path.name}: unsafe installed build_info.hpp: {exc}"
                ) from exc
        if version_tuple(version) >= version_tuple(matrix.capability_handoff_floor):
            prefix = "pulp-sdk/"
            expected_runtime = (
                frozenset()
                if ui_from_vellum
                else sdk_import_design_runtime_members(platform, matrix, version)
            )
            runtime_prefixes = tuple(fold_member_path(p) for p in SDK_IMPORTER_RUNTIME_PREFIXES)
            actual_runtime = {
                name for name in archive.folded_names if name.startswith(runtime_prefixes)
            }
            folded_expected_runtime = {fold_member_path(name) for name in expected_runtime}
            if actual_runtime != folded_expected_runtime:
                raise ContentError(
                    f"{path.name}: importer runtime matrix mismatch; "
                    f"missing={sorted(folded_expected_runtime - actual_runtime)}, "
                    f"stale_or_unexpected={sorted(actual_runtime - folded_expected_runtime)}"
                )
            try:
                verify_capability_handoff_payload(
                    handoff_bytes=archive.read(
                        prefix + HANDOFF_PATH.as_posix(), limit=16 * 1024 * 1024
                    ),
                    handoff_schema_bytes=archive.read(
                        prefix + HANDOFF_SCHEMA_PATH.as_posix()
                    ),
                    importer_bytes=None
                    if ui_from_vellum
                    else archive.read(
                        prefix + importer_path(platform).as_posix(),
                        limit=512 * 1024 * 1024,
                    ),
                    importer_runtime_bytes=None
                    if ui_from_vellum
                    else {
                        member.removeprefix(prefix): archive.read(
                            member, limit=256 * 1024 * 1024
                        )
                        for member in expected_runtime
                    },
                    capability_bytes=archive.read(
                        prefix + CAPABILITIES_PATH.as_posix(),
                        limit=16 * 1024 * 1024,
                    ),
                    capability_schema_bytes=archive.read(
                        prefix + CAPABILITIES_SCHEMA_PATH.as_posix(),
                        limit=16 * 1024 * 1024,
                    ),
                    expected_sdk_source_sha=source_sha,
                    expected_platform=platform,
                )
            except HandoffError as exc:
                raise ContentError(
                    f"{path.name}: invalid agent capability handoff: {exc}"
                ) from exc
        if not platform.startswith("windows-"):
            require_executable(
                archive,
                sdk_executable_members(platform, matrix, version, names)
                | bundled_runtime_members(names),
            )
            require_sdk_rpath_closure(archive, platform)
        if control_standalone_host_required(platform, matrix, version):
            require_mode(archive, CONTROL_STANDALONE_HOST_SDK_MEMBER, 0o700)
            require_mode(archive, CONTROL_STANDALONE_HOST_SDK_MANIFEST, 0o600)
            verify_control_standalone_host(
                archive,
                CONTROL_STANDALONE_HOST_SDK_MEMBER,
                CONTROL_STANDALONE_HOST_SDK_MANIFEST,
                expected_registry_digest,
                ui_from_vellum=sdk_ui_from_vellum(archive),
            )

        if sdk_license_texts_required(matrix, version):
            first_party = {
                fold_member_path(sdk_library_member(stem, platform))
                for stem in expected_pulp_libraries(platform, matrix, ui_from_vellum)
            }
            verify_sdk_notices(archive, _notice_checkout(source_root), platform, version, first_party)

        if not platform.startswith("darwin-"):
            apple_libraries = {fold_member_path(name) for name in (
                "pulp-sdk/lib/libausdk.a", "pulp-sdk/lib/ausdk.lib",
            )}
            apple_prefix = fold_member_path("pulp-sdk/external/AudioUnitSDK/")
            apple_only = sorted(
                name for name in archive.folded_names
                if name in apple_libraries or name.startswith(apple_prefix)
            )
            if apple_only:
                raise ContentError(f"{path.name}: stale Apple-only SDK products: {apple_only[:10]}")


def verify_native_macos_signatures(
    asset_dir: Path,
    platform: str,
    version: str,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    *,
    _archives: dict[str, Archive] | None = None,
) -> None:
    if not platform.startswith("darwin-"):
        return
    if sys.platform != "darwin":
        raise ContentError("--native-signatures for Darwin archives requires a macOS runner")

    sdk_name = sdk_asset_name(platform)
    with tempfile.TemporaryDirectory(prefix="pulp-release-signatures-") as td:
        root = Path(td)
        for asset_name in (cli_asset_name(platform), sdk_name):
            asset = asset_dir / asset_name
            is_sdk = asset_name == sdk_name
            context = nullcontext(_archives[asset_name]) if _archives is not None else Archive(
                asset, require_archive_format(asset, platform, sdk=is_sdk)
            )
            with context as archive:
                if is_sdk:
                    members = sdk_executable_members(platform, matrix, version, set(archive.members)) | {
                        "pulp-sdk/lib/libwgpu_native.dylib"
                    } | darwin_native_members(archive)
                else:
                    members = cli_binary_members(platform, matrix, version) | {
                        cli_runtime_member(platform)
                    }
                # Bundled Node ships as an executable, so it is signed too.
                for member in sorted(members | bundled_runtime_members(archive.members)):
                    data = archive.read(member, limit=256 * 1024 * 1024)
                    target = root / asset_name / member
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(data)
                    target.chmod(0o755)
                    result = subprocess.run(
                        ["codesign", "--verify", "--strict", "--verbose=2", str(target)],
                        capture_output=True,
                        text=True,
                        encoding="utf-8",
                    )
                    if result.returncode != 0:
                        detail = (result.stderr or result.stdout).strip()
                        raise ContentError(
                            f"{asset_name}:{member}: invalid or missing code signature: {detail}"
                        )


def verify_platform(
    asset_dir: Path,
    platform: str,
    version: str,
    source_sha: str,
    *,
    native_signatures: bool,
    matrix: ProductMatrix = DEFAULT_MATRIX,
    expected_registry_digest: str | None = None,
    source_root: Path | None = None,
) -> None:
    if platform not in matrix.platforms:
        raise ContentError(f"unsupported release platform: {platform}")
    cli = asset_dir / cli_asset_name(platform)
    sdk = asset_dir / sdk_asset_name(platform)
    for path in (cli, sdk):
        if not path.is_file():
            raise ContentError(f"missing release archive: {path.name}")
    # The CLI and the SDK are separate builds (release-cli builds the CLI in
    # build/ and the SDK in build-sdk/), so they can differ in UI mode, and the
    # SDK's mode says nothing about the CLI's. A CLI archive at or past
    # cli_ui_mode_floor records its own mode and is judged by it. Below the
    # floor the CLI is judged as a build with Pulp's own UI: release-cli
    # configures build/ without the Vellum UI mode, so its Standalone host holds
    # the full composition even beside a Vellum-mode SDK.
    # Keep the checked readers alive for signature verification; calling the
    # signature API directly still validates formats and framing itself.
    with ExitStack() as stack:
        archives = {
            path.name: stack.enter_context(Archive(
                path, require_archive_format(path, platform, sdk=path == sdk)
            )) for path in (cli, sdk)
        }
        verify_cli_archive(
            cli,
            platform,
            version,
            matrix,
            expected_registry_digest,
            source_root,
            ui_from_vellum=False,
            _archive=archives[cli.name],
        )
        verify_sdk_archive(
            sdk, platform, version, source_sha, matrix, expected_registry_digest,
            source_root=source_root, _archive=archives[sdk.name],
        )
        if native_signatures:
            verify_native_macos_signatures(
                asset_dir, platform, version, matrix, _archives=archives
            )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("asset_dir", type=Path)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--platform", choices=PLATFORMS)
    group.add_argument("--all-platforms", action="store_true")
    parser.add_argument("--version", required=True, help="Release version without the leading v")
    parser.add_argument(
        "--source-sha", required=True, help="Exact 40-character release-tag commit"
    )
    parser.add_argument("--matrix", type=Path, default=DEFAULT_MATRIX_PATH)
    parser.add_argument(
        "--control-registry-digest",
        help="Frozen registry digest from the exact source ref that built the release",
    )
    parser.add_argument(
        "--source-dir",
        type=Path,
        help="source checkout used to verify CLI runtime bytes and SDK notices",
    )
    parser.add_argument("--native-signatures", action="store_true")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        matrix = ProductMatrix.load(args.matrix, args.version)
        # --all-platforms means "everything this release SHIPS", which is the
        # active subset — the full `platforms` inventory keeps serving
        # per-platform verification of any era's archives.
        platforms = (
            matrix.active_platforms if args.all_platforms else (args.platform,)
        )
        if version_tuple(args.version) < version_tuple(matrix.contract_floor):
            print(
                f"SKIP: {args.version} predates release-content contract "
                f"{matrix.contract_floor}"
            )
            return 0
        for platform in platforms:
            assert platform is not None
            verify_platform(
                args.asset_dir,
                platform,
                args.version,
                args.source_sha,
                native_signatures=args.native_signatures,
                matrix=matrix,
                expected_registry_digest=args.control_registry_digest,
                source_root=args.source_dir,
            )
            print(f"OK: {platform} release archives match the product matrix")
    except (ContentError, OSError, UnicodeError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
