#!/usr/bin/env python3
"""Negative controls for the release artifact content watchdog."""

from __future__ import annotations

import importlib.util
import hashlib
import gzip
import io
import json
import os
import re
import struct
import subprocess
import tarfile
import tempfile
import unittest
import warnings
import zipfile
import zlib
import sys
from dataclasses import replace
from pathlib import Path
from unittest import mock


sys.path.insert(0, str(Path(__file__).resolve().parent))

from repo_source_scan import iter_sources  # noqa: E402

SCRIPT = Path(__file__).with_name("release_artifact_contents.py")
spec = importlib.util.spec_from_file_location("release_artifact_contents", SCRIPT)
assert spec and spec.loader
rac = importlib.util.module_from_spec(spec)
sys.modules["release_artifact_contents"] = rac
spec.loader.exec_module(rac)

VERSION = "9.8.7"
ROOT = SCRIPT.parents[2]
CONTROL_REGISTRY_DIGEST_INCLUDE = (
    ROOT / "inspect" / "include" / "pulp" / "inspect" / "control_registry_digest.inc"
)


def canonical_control_registry_digest() -> str:
    """Read the checked-in registry digest straight from its canonical include.

    The digest is derived from the capability registry, so a copy of it here
    would have to be retyped on every registry change. Reading the include
    keeps this suite's oracle independent of the resolver under test without
    pinning a value that moves.
    """
    match = re.search(
        r'"([0-9a-f]{64})"',
        CONTROL_REGISTRY_DIGEST_INCLUDE.read_text(encoding="utf-8"),
    )
    assert match, f"no registry digest in {CONTROL_REGISTRY_DIGEST_INCLUDE}"
    return match.group(1)

INSTALL_RULES = SCRIPT.parents[1] / "cmake" / "PulpInstallRules.cmake"
SKIA_CACHE = SCRIPT.parents[1] / "cmake" / "PulpSkiaCache.cmake"
IMPORT_DESIGN_RUNTIME_MANIFEST = (
    SCRIPT.parents[1] / "import-design" / "browser_capture" / "runtime_manifest.txt"
)


class SkiaSdkInstallBoundary(unittest.TestCase):
    def test_source_receipt_archive_is_not_installed(self) -> None:
        # The checkout tree is installed by PulpInstallRules.cmake, the resolved
        # one by pulp_install_skia_tree() in PulpSkiaCache.cmake.
        for rules in (INSTALL_RULES, SKIA_CACHE):
            with self.subTest(rules=rules.name):
                self.assertEqual(
                    rules.read_text(encoding="utf-8").count(
                        'PATTERN ".skia-source-archive.zip" EXCLUDE'
                    ),
                    1,
                    "both resolved and checkout Skia install paths must exclude the "
                    "large validation-only source archive",
                )
        self.assertIn(
            'pulp_install_skia_tree("${SKIA_DIR}")', INSTALL_RULES.read_text(encoding="utf-8")
        )


def installed_sdk_targets(text: str | None = None) -> set[str]:
    if text is None:
        text = INSTALL_RULES.read_text(encoding="utf-8")
    bracket_comments = re.findall(
        r"#\[(=*)\[(.*?)\]\1\]",
        text,
        flags=re.DOTALL,
    )
    line_comments = re.findall(r"#[^\n]*", text)
    if any(
        re.search(r"\bPULP_SDK_TARGETS\b", comment, flags=re.IGNORECASE)
        for comment in [
            *(body for _, body in bracket_comments),
            *line_comments,
        ]
    ):
        raise AssertionError("PULP_SDK_TARGETS must not appear in comments")
    commands = re.findall(
        r"\b([a-z_]+)\s*\(([^)]*\bPULP_SDK_TARGETS\b[^)]*)\)",
        text,
        flags=re.IGNORECASE | re.DOTALL,
    )
    occurrence_count = len(
        re.findall(r"\bPULP_SDK_TARGETS\b", text, flags=re.IGNORECASE)
    )
    parsed_occurrence_count = sum(
        len(re.findall(r"\bPULP_SDK_TARGETS\b", body, flags=re.IGNORECASE))
        for _, body in commands
    )
    if parsed_occurrence_count != occurrence_count:
        raise AssertionError("a PULP_SDK_TARGETS use is no longer parseable")
    targets: set[str] = set()
    set_count = 0
    install_count = 0
    for command, body in commands:
        tokens = body.split()
        command = command.upper()
        if command == "SET" and tokens[0] == "PULP_SDK_TARGETS":
            set_count += 1
            operands = tokens[1:]
        elif (
            command == "LIST"
            and len(tokens) >= 2
            and tokens[0].upper() == "APPEND"
            and tokens[1] == "PULP_SDK_TARGETS"
        ):
            operands = tokens[2:]
        elif command == "FOREACH" and tokens == [
            "_sdk_target",
            "IN",
            "LISTS",
            "PULP_SDK_TARGETS",
        ]:
            continue
        elif command in (
            "PULP_VELLUM_IN_TREE_DROP_UI_TARGETS",
            "PULP_VELLUM_IN_TREE_DROP_UNBUILT_TARGETS",
        ) and tokens == ["PULP_SDK_TARGETS"]:
            # The in-tree Vellum mode only ever removes targets from the set.
            continue
        elif (
            command == "INSTALL"
            and len(tokens) >= 2
            and tokens[0].upper() == "TARGETS"
            and tokens[1] == "${PULP_SDK_TARGETS}"
            and tokens.count("${PULP_SDK_TARGETS}") == 1
        ):
            install_count += 1
            continue
        else:
            raise AssertionError(
                f"unsupported PULP_SDK_TARGETS use in {command.lower()}()"
            )
        if not operands or any(
            re.fullmatch(r"pulp-[a-z0-9-]+", operand) is None
            for operand in operands
        ):
            raise AssertionError(
                "PULP_SDK_TARGETS mutations must contain only literal targets"
            )
        targets.update(operands)
    if set_count != 1:
        raise AssertionError("PULP_SDK_TARGETS must have exactly one canonical set()")
    if install_count != 1:
        raise AssertionError(
            "PULP_SDK_TARGETS must have exactly one canonical install() consumer"
        )
    return targets


def conditional_sdk_target_append(text: str, target: str) -> bool:
    """Return true only when the target append is inside its matching if block."""
    lines = text.splitlines()
    opener = re.compile(rf"^\s*if\s*\(\s*TARGET\s+{re.escape(target)}\s*\)\s*$", re.IGNORECASE)
    append = re.compile(rf"\blist\s*\(\s*APPEND\s+PULP_SDK_TARGETS\s+{re.escape(target)}\s*\)", re.IGNORECASE)
    for index, line in enumerate(lines):
        if not opener.match(line):
            continue
        depth = 1
        body = []
        for nested in lines[index + 1:]:
            if re.match(r"^\s*if\s*\(", nested, re.IGNORECASE):
                depth += 1
            elif re.match(r"^\s*endif\s*\(", nested, re.IGNORECASE):
                depth -= 1
                if depth == 0:
                    return any(append.search(item) for item in body)
            body.append(nested)
        raise AssertionError(f"unterminated conditional for {target}")
    return False


def interface_library_targets_from_text(text: str) -> set[str]:
    text = re.sub(
        r"#\[(=*)\[.*?\]\1\]",
        "",
        text,
        flags=re.DOTALL,
    )
    text = re.sub(r"#[^\n]*", "", text)
    return set(
        re.findall(
            r"\badd_library\s*\(\s*(pulp-[a-z0-9-]+)\s+INTERFACE\b",
            text,
            flags=re.IGNORECASE,
        )
    )


# Source directories the root build installs SDK library targets from. The
# traversal is an explicit allowlist rather than a repo-wide walk: a walk from
# the repository root also descends into build directories, fetched dependency
# sources, and nested checkouts, so generated files there decide whether a
# target counts as header-only. A source directory missing from this list fails
# closed - its targets stay in the archive set and the release-matrix
# comparison reports the drift.
INTERFACE_TARGET_SOURCE_DIRS = ("core", "inspect", "integrations", "ship", "tools")


def interface_target_definition_files(root: Path = ROOT) -> list[Path]:
    files = [root / "CMakeLists.txt"]
    for name in INTERFACE_TARGET_SOURCE_DIRS:
        files.extend(iter_sources(root / name, ("CMakeLists.txt",)))
    files.extend(iter_sources(root / "tools" / "cmake", ("*.cmake",)))
    return files


def interface_library_targets(root: Path = ROOT) -> set[str]:
    targets: set[str] = set()
    for path in interface_target_definition_files(root):
        text = path.read_text(encoding="utf-8")
        targets.update(interface_library_targets_from_text(text))
    return targets


SOURCE_SHA = "a" * 40
FIXTURE_IMPORTER = b"fixture importer executable"
FIXTURE_CAPABILITIES = b'{"schema":"fixture.agent-capabilities.v1"}\n'
FIXTURE_CAPABILITIES_SCHEMA = json.dumps(
    {
        "type": "object",
        "additionalProperties": False,
        "required": ["schema"],
        "properties": {
            "schema": {"const": "fixture.agent-capabilities.v1"}
        },
    }
).encode()
FIXTURE_HANDOFF_SCHEMA = (
    ROOT / "docs/status/agent-capability-handoff.schema.json"
).read_bytes()


# Spelled out rather than derived from the module under test: a fixture built
# from the constant it checks agrees with that constant by construction and can
# never fail. These are the two sets CMake declares -- the operations every build
# emits, and those plus the GPU health probe under PULP_ENABLE_GPU.
STANDALONE_BASE_CAPABILITIES = [
    "dev.pulp.instance/read@1",
    "dev.pulp.state/read@1",
]
STANDALONE_GPU_CAPABILITIES = [
    "dev.pulp.gpu/health.read@1",
    "dev.pulp.instance/read@1",
    "dev.pulp.state/read@1",
]


def standalone_manifest_payload(capabilities: list[str] | None = None) -> bytes:
    document = {
        "schema": "dev.pulp.control/artifact-manifest@1",
        "schema_version": 1,
        "profile": "developer-local",
        "target": "pulp-control-standalone-host",
        "product_name": "Pulp Control Standalone Host",
        "bundle_id": "dev.pulp.control-standalone-host",
        "build_id": "build:0123456789abcdef0123456789abcdef",
        "registry_digest": rac._control_registry_digest(),
        "endpoint_included": True,
        "unsafe_runtime_eval_acknowledged": False,
        "permission_terms": list(rac.CONTROL_MANIFEST_PERMISSION_TERMS),
        "capabilities": list(
            STANDALONE_GPU_CAPABILITIES if capabilities is None else capabilities
        ),
    }
    return rac._canonical_standalone_manifest(document)


def broker_capability_markers() -> dict[str, str]:
    """contract -> marker, derived from capability_definitions.inc as the broker does."""
    text = (ROOT / "inspect/include/pulp/inspect/capability_definitions.inc").read_text(
        encoding="utf-8"
    )
    markers = {}
    for adapter, contract in re.findall(
        r'^PULP_INSPECT_CAPABILITY\(\w+, "([^"]+)", "([^"]+)"', text, re.M
    ):
        markers[contract] = (
            "PULP_INSPECT_CAPABILITY_" + re.sub(r"[^A-Z0-9]", "_", adapter.upper()) + "_V1"
        )
    return markers


def standalone_host_payload(
    capabilities: list[str] | None = None, omit: tuple[str, ...] = ()
) -> bytes:
    """A host binary stand-in carrying the binding markers and one marker per
    declared capability, less any capability named in ``omit``."""
    declared = capabilities if capabilities is not None else STANDALONE_GPU_CAPABILITIES
    digest = hashlib.sha256(standalone_manifest_payload(capabilities)).hexdigest()
    markers = broker_capability_markers()
    parts = [
        "PULP_STANDALONE_COMPONENT_V1",
        "PULP_INSPECT_SHIPPING_MANIFEST_V1",
        "PULP_CONTROL_PROFILE_DEVELOPER_LOCAL_V1",
        f"PULP_CONTROL_MANIFEST_SHA256_{digest}_V1",
    ] + [markers[c] for c in declared if c in markers and c not in omit]
    return "\0".join(parts).encode()


def cli_ui_mode_payload(ui_from_vellum: bool) -> bytes:
    return (json.dumps({"schema": rac.CLI_UI_MODE_SCHEMA,
                        "ui_from_vellum": ui_from_vellum}) + "\n").encode()


def make_fixture_notices(checkout: Path = ROOT) -> dict[str, bytes]:
    with tempfile.TemporaryDirectory() as td:
        subprocess.run(
            [sys.executable, str(checkout / "tools/deps/notices.py"), "--out", td,
             "--sdk-version", VERSION],
            check=True, capture_output=True,
        )
        output = Path(td)
        return {
            "pulp-sdk/NOTICE.md": (checkout / "NOTICE.md").read_bytes(),
            **{f"pulp-sdk/share/pulp/notices/{path.relative_to(output).as_posix()}": path.read_bytes()
               for path in output.rglob("*") if path.is_file()},
        }


FIXTURE_NOTICES = make_fixture_notices()


def member_payload(name: str, platform: str = "linux-x64") -> bytes:
    if name == rac.CLI_UI_MODE_MEMBER:
        return cli_ui_mode_payload(False)
    if name == "pulp-sdk/share/pulp/gpu-recipes.yaml":
        return (ROOT / "docs/status/gpu-recipes.yaml").read_bytes()
    if name == "pulp-sdk/share/pulp/gpu-recipes.schema.json":
        return (ROOT / "docs/status/gpu-recipes.schema.json").read_bytes()
    if name in {
        rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST,
        rac.CONTROL_STANDALONE_HOST_SDK_MANIFEST,
    }:
        return standalone_manifest_payload()
    if name in {
        rac.CONTROL_STANDALONE_HOST_CLI_MEMBER,
        rac.CONTROL_STANDALONE_HOST_SDK_MEMBER,
    }:
        return standalone_host_payload()
    if name in FIXTURE_NOTICES:
        return FIXTURE_NOTICES[name]
    if name == "pulp-sdk/version.txt":
        return f"{VERSION}\n".encode()
    if name == "pulp-sdk/sdk_build_type.txt":
        return b"Release\n"
    if name == "pulp-sdk/sdk-provenance.json":
        return (
            json.dumps(
                {
                    "schema": "pulp.sdk-provenance.v1",
                    "kind": "release",
                    "profile": "official-release",
                    "distribution_eligible": True,
                    "sdk_version": VERSION,
                    "source_git_ref": f"v{VERSION}",
                    "source_git_sha": SOURCE_SHA,
                    "source_git_dirty": False,
                    "platform": platform,
                    "build_type": "Release",
                    "features": {"audio_probes": False, "inspector": True},
                }
            )
            + "\n"
        ).encode()
    if name == "pulp-sdk/include/pulp/runtime/build_info.hpp":
        return (
            "#pragma once\n"
            "#include <string_view>\n"
            "namespace pulp::runtime {\n"
            'inline constexpr std::string_view kBuildType = "Release";\n'
            'inline constexpr std::string_view kBuildIso8601 = "2026-08-10T00:00:00Z";\n'
            f'inline constexpr std::string_view kGitSha = "{SOURCE_SHA[:7]}";\n'
            "inline constexpr bool kGitDirty = false;\n"
            f'inline constexpr std::string_view kSdkVersion = "{VERSION}";\n'
            f'inline constexpr std::string_view kStampLabel = "{VERSION} fixture";\n'
            "}\n"
        ).encode()
    importer = (
        "pulp-sdk/bin/pulp-import-design.exe"
        if platform.startswith("windows-")
        else "pulp-sdk/bin/pulp-import-design"
    )
    if name == importer:
        return FIXTURE_IMPORTER
    if name == "pulp-sdk/share/pulp/agent-capabilities.json":
        return FIXTURE_CAPABILITIES
    if name == "pulp-sdk/share/pulp/agent-capabilities.schema.json":
        return FIXTURE_CAPABILITIES_SCHEMA
    if name == "pulp-sdk/share/pulp/agent-capability-handoff.schema.json":
        return FIXTURE_HANDOFF_SCHEMA
    if name == "pulp-sdk/share/pulp/agent-capability-handoff.json":
        document = {
            "$schema": "agent-capability-handoff.schema.json",
            "schema": "pulp.agent-capability-handoff.v2",
            "sdk_source_sha": SOURCE_SHA,
            "platform": platform,
            "ui_from_vellum": False,
            "schemas": {
                "handoff": {
                    "path": "share/pulp/agent-capability-handoff.schema.json",
                    "sha256": hashlib.sha256(FIXTURE_HANDOFF_SCHEMA).hexdigest(),
                },
                "agent_capabilities": {
                    "path": "share/pulp/agent-capabilities.schema.json",
                    "sha256": hashlib.sha256(FIXTURE_CAPABILITIES_SCHEMA).hexdigest(),
                },
            },
            "importer": {
                "path": importer.removeprefix("pulp-sdk/"),
                "sha256": hashlib.sha256(FIXTURE_IMPORTER).hexdigest(),
                "runtime": [
                    {
                        "path": member.removeprefix("pulp-sdk/"),
                        "sha256": hashlib.sha256(
                            member_payload(member, platform)
                        ).hexdigest(),
                    }
                    for member in sorted(
                        rac.sdk_import_design_runtime_members(
                            platform, rac.DEFAULT_MATRIX, VERSION
                        )
                    )
                ],
            },
            "agent_capabilities": {
                "path": "share/pulp/agent-capabilities.json",
                "sha256": hashlib.sha256(FIXTURE_CAPABILITIES).hexdigest(),
                "content": json.loads(FIXTURE_CAPABILITIES),
            },
        }
        return (json.dumps(document) + "\n").encode()
    return b"fixture"


def write_archive(
    path: Path,
    members: set[str],
    *,
    as_zip: bool,
    platform: str = "linux-x64",
    mode_overrides: dict[str, int] | None = None,
    payload_overrides: dict[str, bytes] | None = None,
) -> None:
    mode_overrides = mode_overrides or {}
    payload_overrides = payload_overrides or {}
    if "pulp-sdk/share/pulp/notices/notices.json" in members:
        members = members | (FIXTURE_NOTICES.keys() - {"pulp-sdk/NOTICE.md",
                                                         "pulp-sdk/share/pulp/notices/licenses/vst3-sdk.txt"})
    if as_zip:
        with zipfile.ZipFile(path, "w") as archive:
            for name in sorted(members):
                info = zipfile.ZipInfo(name)
                info.external_attr = mode_overrides.get(name, 0o755) << 16
                archive.writestr(
                    info, payload_overrides.get(name, member_payload(name, platform))
                )
        return
    with tarfile.open(path, "w:gz") as archive:
        for name in sorted(members):
            data = payload_overrides.get(name, member_payload(name, platform))
            info = tarfile.TarInfo(name)
            info.size = len(data)
            if name in {
                rac.CONTROL_STANDALONE_HOST_CLI_MEMBER,
                rac.CONTROL_STANDALONE_HOST_SDK_MEMBER,
            }:
                default_mode = 0o700
            elif name in {
                rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST,
                rac.CONTROL_STANDALONE_HOST_SDK_MANIFEST,
            }:
                default_mode = 0o600
            elif (
                "/bin/" in name
                # The bundled Node runtime ships executable, as in real releases.
                or name == "browser_capture/node"
                or name
                in rac.cli_binary_members(platform, rac.DEFAULT_MATRIX, VERSION)
                or name
                in rac.sdk_binary_members(platform, rac.DEFAULT_MATRIX, VERSION)
            ):
                default_mode = 0o755
            else:
                default_mode = 0o644
            info.mode = mode_overrides.get(name, default_mode)
            archive.addfile(info, io.BytesIO(data))


def vellum_mode_sdk_overrides(platform: str) -> dict[str, bytes]:
    """Payloads that turn a fixture SDK into one whose UI comes from Vellum."""
    provenance = json.loads(member_payload("pulp-sdk/sdk-provenance.json", platform))
    provenance["ui_from_vellum"] = True
    handoff = json.loads(
        member_payload("pulp-sdk/share/pulp/agent-capability-handoff.json", platform)
    )
    handoff["importer"] = None
    handoff["ui_from_vellum"] = True
    return {
        rac.SDK_PULP_CONFIG_MEMBER: b'set(PULP_SDK_UI_FROM_VELLUM "ON")\n',
        "pulp-sdk/sdk-provenance.json": (json.dumps(provenance) + "\n").encode(),
        "pulp-sdk/share/pulp/agent-capability-handoff.json": (
            json.dumps(handoff) + "\n"
        ).encode(),
    }


def make_platform(root: Path, platform: str) -> tuple[set[str], set[str]]:
    cli = set(rac.cli_members(platform, rac.DEFAULT_MATRIX, VERSION))
    sdk = set(rac.required_sdk_members(platform, rac.DEFAULT_MATRIX, VERSION))
    write_archive(
        root / rac.cli_asset_name(platform),
        cli,
        as_zip=platform.startswith("windows-"),
        platform=platform,
    )
    # Windows SDKs intentionally have a .tar.gz name but ZIP bytes.
    write_archive(
        root / rac.sdk_asset_name(platform),
        sdk,
        as_zip=platform.startswith("windows-"),
        platform=platform,
    )
    return cli, sdk


class ReleaseArtifactContentsTests(unittest.TestCase):

    def test_production_cli_mode_floor_applies_to_every_release_platform(self) -> None:
        for platform in rac.DEFAULT_MATRIX.platforms:
            for version, required in (("1.288.2", False), ("1.288.3", True),
                                      ("1.288.4", True)):
                with self.subTest(platform=platform, version=version):
                    self.assertIs(
                        rac.cli_ui_mode_required(platform, rac.DEFAULT_MATRIX, version),
                        required,
                    )
                    with tempfile.TemporaryDirectory() as td:
                        path = Path(td) / rac.cli_asset_name(platform)
                        members = set(rac.cli_members(platform, rac.DEFAULT_MATRIX, version))
                        if required:
                            write_archive(
                                path, members, as_zip=platform.startswith("windows-"),
                                platform=platform,
                            )
                            rac.verify_cli_archive(path, platform, version)
                            members.remove(rac.CLI_UI_MODE_MEMBER)
                        write_archive(
                            path, members, as_zip=platform.startswith("windows-"),
                            platform=platform,
                        )
                        if required:
                            with self.assertRaisesRegex(rac.ContentError, rac.CLI_UI_MODE_MEMBER):
                                rac.verify_cli_archive(path, platform, version)
                        else:
                            rac.verify_cli_archive(path, platform, version)

    def test_relocated_backfill_verifier_resolves_registry_from_checkout(self) -> None:
        with tempfile.TemporaryDirectory() as td, mock.patch.dict(
            os.environ, {"GITHUB_WORKSPACE": str(ROOT)}
        ), mock.patch.object(rac, "__file__", str(Path(td) / "release_artifact_contents.py")):
            self.assertEqual(
                rac._control_registry_digest(),
                canonical_control_registry_digest(),
            )

    def test_cli_contract_tracks_import_design_runtime_manifest(self) -> None:
        runtime_manifest = (
            ROOT
            / "tools"
            / "import-design"
            / "browser_capture"
            / "runtime_manifest.txt"
        )
        runtime_members = {
            f"browser_capture/{line.strip()}"
            for line in runtime_manifest.read_text(encoding="utf-8").splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        }

        unix_members = rac.cli_members(
            "darwin-arm64", rac.DEFAULT_MATRIX, VERSION
        )
        windows_members = rac.cli_members(
            "windows-x64", rac.DEFAULT_MATRIX, VERSION
        )
        self.assertTrue(runtime_members)
        self.assertLessEqual(runtime_members, unix_members)
        self.assertLessEqual(runtime_members, windows_members)
        self.assertIn("pulp-import-design", unix_members)
        self.assertIn("pulp-import-design.exe", windows_members)
        self.assertIn(
            rac.MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER, unix_members
        )
        self.assertIn(
            rac.MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER, windows_members
        )
        self.assertIn("pulp-control-broker", unix_members)
        self.assertNotIn("pulp-control-broker", windows_members)

    def test_node_runtime_contract_is_platform_named_and_version_floored(self) -> None:
        for platform, executable in (
            ("darwin-arm64", "node"),
            ("linux-x64", "node"),
            ("windows-x64", "node.exe"),
        ):
            with self.subTest(platform=platform):
                cli_before = rac.cli_members(
                    platform, rac.DEFAULT_MATRIX, "0.813.0"
                )
                cli_at_floor = rac.cli_members(
                    platform, rac.DEFAULT_MATRIX, "0.813.1"
                )
                sdk_at_floor = rac.required_sdk_members(
                    platform, rac.DEFAULT_MATRIX, "0.813.1"
                )
                self.assertNotIn(f"browser_capture/{executable}", cli_before)
                self.assertNotIn("browser_capture/node.LICENSE", cli_before)
                self.assertIn(f"browser_capture/{executable}", cli_at_floor)
                self.assertIn("browser_capture/node.LICENSE", cli_at_floor)
                self.assertIn(
                    f"pulp-sdk/bin/browser_capture-v1/{executable}", sdk_at_floor
                )
                self.assertIn(
                    "pulp-sdk/bin/browser_capture-v1/node.LICENSE", sdk_at_floor
                )

    def test_materialized_binding_contract_is_version_floored(self) -> None:
        member = rac.MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER
        sdk_member = "pulp-sdk/bin/" + member
        sibling_members = {
            "pulp-sdk/bin/" + sibling
            for sibling in rac.MATERIALIZED_RUNTIME_SIBLING_CLI_MEMBERS
        }
        for platform in ("darwin-arm64", "linux-x64", "windows-x64"):
            with self.subTest(platform=platform):
                before = rac.cli_members(platform, rac.DEFAULT_MATRIX, "0.917.0")
                at_floor = rac.cli_members(platform, rac.DEFAULT_MATRIX, VERSION)
                sdk_before = rac.required_sdk_members(
                    platform, rac.DEFAULT_MATRIX, "0.917.0"
                )
                sdk_at_floor = rac.required_sdk_members(
                    platform, rac.DEFAULT_MATRIX, VERSION
                )
                self.assertNotIn(member, before)
                self.assertIn(member, at_floor)
                self.assertNotIn(sdk_member, sdk_before)
                self.assertIn(sdk_member, sdk_at_floor)
                self.assertTrue(sibling_members.isdisjoint(sdk_before))
                self.assertTrue(sibling_members <= sdk_at_floor)

    def test_illustrator_helper_is_version_floored(self) -> None:
        member = "import-design/illustrator_to_svg.py"
        sdk_member = "pulp-sdk/bin/" + member
        for platform in ("darwin-arm64", "linux-x64", "windows-x64"):
            with self.subTest(platform=platform):
                before = rac.cli_members(platform, rac.DEFAULT_MATRIX, "1.11.9")
                at_floor = rac.cli_members(platform, rac.DEFAULT_MATRIX, "1.12.0")
                sdk_before = rac.required_sdk_members(
                    platform, rac.DEFAULT_MATRIX, "1.11.9"
                )
                sdk_at_floor = rac.required_sdk_members(
                    platform, rac.DEFAULT_MATRIX, "1.12.0"
                )
                self.assertNotIn(member, before)
                self.assertIn(member, at_floor)
                self.assertNotIn(sdk_member, sdk_before)
                self.assertIn(sdk_member, sdk_at_floor)

    def test_materialized_runtime_siblings_are_installed_into_sdk(self) -> None:
        cmake = (
            ROOT / "tools" / "import-design" / "CMakeLists.txt"
        ).read_text(encoding="utf-8")
        self.assertIn(
            '"${_pulp_materialized_source_emitter}"', cmake
        )
        self.assertIn(
            '"${_pulp_materialized_ids_map}"', cmake
        )

    def test_large_private_node_runtime_is_verified(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            archive_path = root / "runtime.tar.gz"
            node_payload = b"n" * (2 * 1024 * 1024)
            write_archive(
                archive_path,
                {"pulp-sdk/bin/browser_capture-v1/node"},
                as_zip=False,
                platform="linux-x64",
                payload_overrides={
                    "pulp-sdk/bin/browser_capture-v1/node": node_payload
                },
            )
            with rac.Archive(archive_path) as archive:
                self.assertEqual(
                    archive.read(
                        "pulp-sdk/bin/browser_capture-v1/node",
                        limit=256 * 1024 * 1024,
                    ),
                    node_payload,
                )

    def test_sdk_license_texts_are_checked_from_their_release_floor(self) -> None:
        manifest = "pulp-sdk/share/pulp/notices/notices.json"
        for platform in ("linux-x64", "windows-x64"):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as td:
                _, sdk = make_platform(Path(td), platform)
                path = Path(td) / rac.sdk_asset_name(platform)
                rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA)
                empty = {manifest: json.dumps({"entries": []}).encode()}
                write_archive(path, sdk, as_zip=platform.startswith("windows-"),
                              platform=platform, payload_overrides=empty)
                with self.assertRaisesRegex(rac.ContentError, "incomplete license texts: .*notices.json"):
                    rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA)
        floor = rac.DEFAULT_MATRIX.sdk_license_texts_floor
        self.assertIn(manifest, rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, floor))
        self.assertNotIn(manifest, rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "1.310.0"))

    def test_current_matrix_must_declare_license_floor(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "matrix.json"
            doc = json.loads(rac.DEFAULT_MATRIX_PATH.read_bytes())
            del doc["sdk_license_texts_floor"]
            path.write_text(json.dumps(doc), encoding="utf-8")
            old = rac.ProductMatrix.load(path)
            self.assertNotIn("pulp-sdk/share/pulp/notices/notices.json",
                             rac.required_sdk_members("linux-x64", old, "1.310.0"))
            with self.assertRaisesRegex(rac.ContentError, "missing sdk_license_texts_floor"):
                rac.required_sdk_members("linux-x64", old, VERSION)

    def test_the_relocated_verifier_loads_license_texts_from_the_checkout(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk = root / rac.sdk_asset_name("linux-x64")
            relative = root / "relocated/release_artifact_contents.py"
            (root / "license_texts.py").write_text(
                "sdk_problems = lambda *args: []\n", encoding="utf-8"
            )
            rac.verify_sdk_archive(sdk, "linux-x64", VERSION, SOURCE_SHA)
            for cached in (False, True):
                with self.subTest(cached=cached), mock.patch.dict(sys.modules), mock.patch.object(
                    rac, "__file__", str(relative)
                ), mock.patch.object(sys, "path", [str(root), *sys.path]), mock.patch.dict(
                    os.environ, {"GITHUB_WORKSPACE": td}
                ):
                    sys.modules.pop("license_texts", None)
                    if cached:
                        sys.modules["license_texts"] = mock.Mock(sdk_problems=lambda *args: [])
                    with self.assertRaisesRegex(rac.ContentError, "could not load license_texts.py"):
                        rac.verify_sdk_archive(sdk, "linux-x64", VERSION, SOURCE_SHA)
                    os.environ["GITHUB_WORKSPACE"] = str(ROOT)
                    rac.verify_sdk_archive(sdk, "linux-x64", VERSION, SOURCE_SHA)

    def test_sdk_refuses_archive_supplied_notice_expectations(self) -> None:
        prefix = "pulp-sdk/share/pulp/notices/"
        manifest = prefix + "notices.json"
        for mode in ("relabel", "substitute", "omit-vst3", "forge-skia"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as td:
                doc = json.loads(FIXTURE_NOTICES[manifest])
                entries = {entry["name"]: entry for entry in doc["entries"]}
                overrides = {}
                if mode == "omit-vst3":
                    doc["entries"].remove(entries["VST3 SDK"])
                    entries["Yoga"]["required_by"].append("vst3-sdk")
                else:
                    entry = entries["Skia" if mode == "forge-skia" else "VST3 SDK"]
                    path = prefix + entry["license_text"]
                    if mode == "forge-skia":
                        primary, _, block = FIXTURE_NOTICES[path].partition(b"License texts: Skia\n")
                        header = block.splitlines(keepends=True)
                        source_lines = b"".join(line for line in header if line.startswith(b"source "))
                        body = b"An incomplete bundled notice.\n"
                        payload = (primary + b"License texts: Skia\n" + source_lines + b"texts sha256 "
                                   + hashlib.sha256(body).hexdigest().encode()
                                   + b"\n" + body + b"End of license texts: Skia\n")
                    elif mode == "relabel":
                        entry["license"] = "LicenseRef-PublicDomain"
                        payload = b"public domain"
                    else:
                        payload = FIXTURE_NOTICES[prefix + "licenses/yoga.txt"]
                    entry["sha256"] = hashlib.sha256(payload).hexdigest()
                    overrides[path] = payload
                overrides[manifest] = json.dumps(doc).encode()
                root = Path(td)
                _, sdk = make_platform(root, "linux-x64")
                path = root / rac.sdk_asset_name("linux-x64")
                if mode == "forge-skia":
                    sdk.add("pulp-sdk/external/skia-build/build/linux-gpu/lib/Release/libskia.a")
                write_archive(path, sdk, as_zip=False, payload_overrides=overrides)
                with self.assertRaisesRegex(rac.ContentError, "notices.json differs from the release checkout"):
                    rac.verify_sdk_archive(path, "linux-x64", VERSION, SOURCE_SHA)

    def test_sdk_rejects_missing_words_even_when_notices_match_source(self) -> None:
        source = (ROOT / "NOTICE.md").read_text(encoding="utf-8")
        for name, removed, detail in (
            ("V8", "     contributors may be used to endorse or promote products derived\n"
                   "     from this software without specific prior written permission.\n",
             "expected 'contributors may be used to'"),
            ("Yoga", "IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,\n"
                     "FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. ",
             "expected 'implied, including but not limited'"),
        ):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                deps = root / "tools/deps"
                deps.mkdir(parents=True)
                for filename in (
                    "license_texts.py", "license_templates.txt", "notices.py", "manifest.json",
                    "NOTICE-Skia.txt", "NOTICE-Dawn.txt", "NOTICE-SDL3.txt",
                ):
                    (deps / filename).write_bytes((ROOT / "tools/deps" / filename).read_bytes())
                platform = "linux-x64"
                _, members = make_platform(root, platform)
                path = root / rac.sdk_asset_name(platform)
                (root / "NOTICE.md").write_text(source, encoding="utf-8")
                rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA, source_root=root)

                heading = f"## {name}\n"
                start = source.index(heading) + len(heading)
                end = source.index("\n## ", start)
                body = source[start:end]
                self.assertEqual(body.count(removed), 1)
                cut = source[:start] + body.replace(removed, "") + source[end:]
                (root / "NOTICE.md").write_text(cut, encoding="utf-8")
                write_archive(path, members, as_zip=False, payload_overrides=make_fixture_notices(root))
                message = rf"licenses/{name.lower()}\.txt lacks its declared .* text \([^\n]*{re.escape(detail)}"
                with self.assertRaisesRegex(rac.ContentError, message):
                    rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA, source_root=root)

    def test_sdk_refuses_unknown_libraries_anywhere_in_the_tree(self) -> None:
        platform = "linux-x64"
        for extra in ("pulp-sdk/bin/nested/new.DLL", "pulp-sdk/lib/libpulp-unlisted.so",
                      "pulp-sdk/external/skia-build/build/linux-gpu/lib/Release/libnew.a"):
            with self.subTest(member=extra), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                _, sdk = make_platform(root, platform)
                path = root / rac.sdk_asset_name(platform)
                write_archive(path, sdk | {extra}, as_zip=False)
                with self.assertRaisesRegex(rac.ContentError, "no trusted license attribution"):
                    rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA)

    def test_sdk_refuses_ambiguous_or_oversize_manifest_before_reading_texts(self) -> None:
        manifest = "pulp-sdk/share/pulp/notices/notices.json"
        original = FIXTURE_NOTICES[manifest]
        doc = json.loads(original)
        doc["entries"] += [doc["entries"][0]]
        for payload, message in (
            (b'{"schema": "ignored", ' + original.lstrip()[1:], "duplicate key"),
            (json.dumps(doc).encode(), "differs from the release checkout"),
            (b" " * 65536 + original, "exceeds read limit"),
        ):
            with self.subTest(problem=message), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                _, sdk = make_platform(root, "linux-x64")
                path = root / rac.sdk_asset_name("linux-x64")
                write_archive(path, sdk, as_zip=False, payload_overrides={manifest: payload})
                original_read = rac.Archive.read
                reads = []

                def record_read(archive, member, **kwargs):
                    if "/notices/licenses/" in member:
                        reads.append(member)
                    return original_read(archive, member, **kwargs)

                with mock.patch.object(rac.Archive, "read", record_read):
                    with self.assertRaisesRegex(rac.ContentError, message):
                        rac.verify_sdk_archive(path, "linux-x64", VERSION, SOURCE_SHA)
                self.assertEqual(reads, [])

    def test_bundled_vellum_notices_and_libraries_use_the_pinned_inventory(self) -> None:
        platform = "darwin-arm64"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _, sdk = make_platform(root, platform)
            path = root / rac.sdk_asset_name(platform)
            receipt = "pulp-sdk/share/pulp/vellum-sdk-manifest.txt"
            namespace = "pulp-sdk/share/pulp/vellum-sdk/1.0.0/"
            library = "sdk/lib/libvellum-runtime.a"
            notice = "sdk/share/doc/Vellum/NOTICE.md"
            text = b"Vellum notice fixture.\n"
            saved_digest = "a" * 64
            inventory = (f"pulp.vellum-sdk-manifest.v3\t{saved_digest}\n"
                         f"file\t{hashlib.sha256(text).hexdigest()}\t{notice}\n"
                         f"file\t{'b' * 64}\t{library}\n").encode()
            (root / "pulp.lock").write_text(json.dumps({"vellum": {
                "tag": "v1.0.0", "sdk": {platform: {
                    "digest": saved_digest, "manifest_digest": hashlib.sha256(inventory).hexdigest(),
                }},
            }}), encoding="utf-8")
            (root / "tools").symlink_to(ROOT / "tools", target_is_directory=True)
            (root / "NOTICE.md").symlink_to(ROOT / "NOTICE.md")
            payloads = {
                receipt: inventory, namespace + notice: text, namespace + library: b"archive",
                "pulp-sdk/NOTICE.md": FIXTURE_NOTICES["pulp-sdk/NOTICE.md"] + b"\n## Vellum SDK\n\n" + text,
            }
            sdk.update(payloads)
            for member, changed, error in (
                (None, None, None),
                (receipt, inventory + b"\n", "differs from the release lock"),
                (namespace + notice, b"altered", "differs from the pinned Vellum notice"),
                (namespace + "sdk/lib/libunknown.a", b"archive", "no trusted license attribution"),
            ):
                with self.subTest(member=member):
                    overrides = payloads if member is None else {**payloads, member: changed}
                    write_archive(path, sdk | overrides.keys(), as_zip=False, platform=platform,
                                  payload_overrides=overrides)
                    if error is None:
                        rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA, source_root=root)
                    else:
                        with self.assertRaisesRegex(rac.ContentError, error):
                            rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA, source_root=root)

    def test_sdk_refuses_unreadable_third_party_notice(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _, sdk = make_platform(root, "linux-x64")
            path = root / rac.sdk_asset_name("linux-x64")
            notice = "pulp-sdk/share/pulp/notices/licenses/yoga.txt"
            write_archive(path, sdk, as_zip=False, mode_overrides={notice: 0o044})
            with self.assertRaisesRegex(rac.ContentError, "owner read permission.*yoga.txt"):
                rac.verify_sdk_archive(path, "linux-x64", VERSION, SOURCE_SHA)

    def test_control_broker_contract_is_darwin_only_and_version_floored(self) -> None:
        self.assertNotIn(
            "pulp-control-broker",
            rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, "0.794.0"),
        )
        self.assertIn(
            "pulp-control-broker",
            rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, "0.795.0"),
        )
        self.assertIn(
            "pulp-sdk/libexec/pulp/pulp-control-broker",
            rac.required_sdk_members(
                "darwin-arm64", rac.DEFAULT_MATRIX, "0.795.0"
            ),
        )
        self.assertNotIn(
            "pulp-sdk/libexec/pulp/pulp-control-broker",
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "9.8.7"),
        )

    def test_control_standalone_host_contract_is_darwin_only_and_version_floored(self) -> None:
        for platform in ("darwin-arm64", "darwin-x64"):
            with self.subTest(platform=platform):
                cli_before = rac.cli_members(platform, rac.DEFAULT_MATRIX, "0.803.0")
                cli_at_floor = rac.cli_members(
                    platform, rac.DEFAULT_MATRIX, "0.803.1"
                )
                sdk_at_floor = rac.required_sdk_members(
                    platform, rac.DEFAULT_MATRIX, "0.803.1"
                )
                self.assertNotIn(
                    rac.CONTROL_STANDALONE_HOST_CLI_MEMBER, cli_before
                )
                self.assertNotIn(
                    rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST, cli_before
                )
                self.assertIn(
                    rac.CONTROL_STANDALONE_HOST_CLI_MEMBER, cli_at_floor
                )
                self.assertIn(
                    rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST, cli_at_floor
                )
                self.assertIn(
                    rac.CONTROL_STANDALONE_HOST_SDK_MEMBER, sdk_at_floor
                )
                self.assertIn(
                    rac.CONTROL_STANDALONE_HOST_SDK_MANIFEST, sdk_at_floor
                )

        for platform in (
            "linux-arm64",
            "linux-x64",
            "windows-arm64",
            "windows-x64",
        ):
            with self.subTest(platform=platform):
                self.assertNotIn(
                    rac.CONTROL_STANDALONE_HOST_CLI_MEMBER,
                    rac.cli_members(platform, rac.DEFAULT_MATRIX, "9.8.7"),
                )
                self.assertNotIn(
                    rac.CONTROL_STANDALONE_HOST_SDK_MEMBER,
                    rac.required_sdk_members(platform, rac.DEFAULT_MATRIX, "9.8.7"),
                )

    def test_cli_contract_preserves_pre_import_design_releases(self) -> None:
        members = rac.cli_members(
            "linux-x64", rac.DEFAULT_MATRIX, "0.763.0"
        )
        self.assertEqual(
            members,
            frozenset({"pulp", "pulp-cpp", "pulp-mcp", "libwgpu_native.so"}),
        )

    def test_interface_target_parser_accepts_cmake_case_and_whitespace(self) -> None:
        self.assertEqual(
            interface_library_targets_from_text(
                "ADD_LIBRARY (pulp-example INTERFACE)"
            ),
            {"pulp-example"},
        )

    def test_interface_target_parser_ignores_cmake_comments(self) -> None:
        self.assertEqual(
            interface_library_targets_from_text(
                """
                # add_library(pulp-line-comment INTERFACE)
                #[[
                add_library(pulp-bracket-comment INTERFACE)
                ]]
                add_library(pulp-live INTERFACE)
                """
            ),
            {"pulp-live"},
        )

    def test_interface_target_scan_ignores_generated_trees(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            planted = {
                "CMakeLists.txt": "add_library(pulp-root INTERFACE)",
                "core/signal/CMakeLists.txt": "add_library(pulp-source INTERFACE)",
                "tools/cmake/PulpThing.cmake": "add_library(pulp-module INTERFACE)",
                "build/_deps/dep-src/CMakeLists.txt": (
                    "add_library(pulp-build-decoy INTERFACE)"
                ),
                "build-cov/CMakeLists.txt": "add_library(pulp-cov-decoy INTERFACE)",
                "external/vendored/CMakeLists.txt": (
                    "add_library(pulp-vendor-decoy INTERFACE)"
                ),
                ".claude/worktrees/agent-0/core/signal/CMakeLists.txt": (
                    "add_library(pulp-nested-checkout-decoy INTERFACE)"
                ),
                "examples/demo/CMakeLists.txt": (
                    "add_library(pulp-example-decoy INTERFACE)"
                ),
                "core/build-cov/CMakeLists.txt": (
                    "add_library(pulp-nested-build-decoy INTERFACE)"
                ),
                "tools/.claude/worktrees/agent-0/cmake/Stale.cmake": (
                    "add_library(pulp-nested-dot-decoy INTERFACE)"
                ),
            }
            for relative, text in planted.items():
                path = root / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding="utf-8")
            self.assertEqual(
                interface_library_targets(root),
                {"pulp-root", "pulp-source", "pulp-module"},
            )

    def test_interface_target_source_dirs_cover_every_tracked_declaration(
        self,
    ) -> None:
        for name in INTERFACE_TARGET_SOURCE_DIRS:
            self.assertTrue(
                (ROOT / name).is_dir(),
                f"allowlisted source directory {name} does not exist",
            )
        try:
            tracked = subprocess.run(
                ["git", "-C", str(ROOT), "ls-files", "-z", "--", "*CMakeLists.txt"],
                capture_output=True,
            )
        except OSError:
            self.skipTest("git is unavailable")
        if tracked.returncode != 0:
            self.skipTest("not a git checkout")
        allowed = {ROOT / "CMakeLists.txt", *interface_target_definition_files()}
        missing = set()
        for name in tracked.stdout.decode().split("\0"):
            if not name:
                continue
            path = ROOT / name
            if path in allowed or not path.exists():
                continue
            if interface_library_targets_from_text(
                path.read_text(encoding="utf-8")
            ):
                missing.add(name)
        self.assertEqual(
            missing,
            set(),
            "INTERFACE_TARGET_SOURCE_DIRS misses a source tree that declares "
            "pulp-* INTERFACE libraries",
        )

    def test_sdk_target_parser_accepts_whitespace_and_multiline_appends(self) -> None:
        self.assertEqual(
            installed_sdk_targets(
                """
                set ( PULP_SDK_TARGETS pulp-one )
                list (
                    APPEND
                    PULP_SDK_TARGETS
                    pulp-two
                )
                install(TARGETS ${PULP_SDK_TARGETS})
                """
            ),
            {"pulp-one", "pulp-two"},
        )

    def test_sdk_target_parser_accepts_the_in_tree_drop_of_ui_targets(self) -> None:
        self.assertEqual(
            installed_sdk_targets(
                """
                set(PULP_SDK_TARGETS pulp-one pulp-two)
                if(PULP_UI_FROM_VELLUM_IN_TREE)
                    pulp_vellum_in_tree_drop_ui_targets(PULP_SDK_TARGETS)
                    pulp_vellum_in_tree_drop_unbuilt_targets(PULP_SDK_TARGETS)
                endif()
                install(TARGETS ${PULP_SDK_TARGETS})
                """
            ),
            {"pulp-one", "pulp-two"},
        )

    def test_sdk_target_parser_rejects_noncanonical_mutations(self) -> None:
        for mutation in (
            "list(PREPEND PULP_SDK_TARGETS pulp-two)",
            "pulp_vellum_in_tree_drop_ui_targets(PULP_SDK_TARGETS pulp-two)",
            "pulp_vellum_in_tree_drop_unbuilt_targets(PULP_SDK_TARGETS pulp-two)",
            "pulp_other_helper(PULP_SDK_TARGETS)",
            "set(pulp_sdk_targets pulp-two)",
            "list(APPEND pulp_sdk_targets pulp-two)",
            "unset(PULP_SDK_TARGETS)",
            "set(PULP_SDK_TARGETS ${PULP_SDK_TARGETS} pulp-two)",
            'list(APPEND PULP_SDK_TARGETS "${_new_target}")',
            "string(APPEND PULP_SDK_TARGETS pulp-two)",
            "if((TRUE) AND PULP_SDK_TARGETS)",
            "install(FILES ${PULP_SDK_TARGETS} DESTINATION lib)",
            "install(TARGETS ${PULP_SDK_TARGETS} ${PULP_SDK_TARGETS})",
            "# set(PULP_SDK_TARGETS pulp-two)",
            "#[[ set(PULP_SDK_TARGETS pulp-two) ]]",
        ):
            with self.subTest(mutation=mutation):
                with self.assertRaises(AssertionError):
                    installed_sdk_targets(
                        "set(PULP_SDK_TARGETS pulp-one)\n"
                        f"{mutation}\n"
                        "install(TARGETS ${PULP_SDK_TARGETS})\n"
                    )

    def test_sdk_target_parser_requires_one_install_consumer(self) -> None:
        for consumers in (
            "",
            """
            install(TARGETS ${PULP_SDK_TARGETS})
            install(TARGETS ${PULP_SDK_TARGETS})
            """,
        ):
            with self.subTest(consumers=consumers):
                with self.assertRaises(AssertionError):
                    installed_sdk_targets(
                        f"set(PULP_SDK_TARGETS pulp-one)\n{consumers}\n"
                    )

    def test_installed_sdk_archives_match_release_matrix(self) -> None:
        install_text = INSTALL_RULES.read_text(encoding="utf-8")
        archive_targets = installed_sdk_targets(install_text) - interface_library_targets()
        for optional in ("pulp-vellum", "pulp-vellum-audio", "pulp-vellum-components", "pulp-vellum-scripted"):
            if conditional_sdk_target_append(install_text, optional):
                archive_targets.discard(optional)
        matrix_targets = set(rac.DEFAULT_MATRIX.pulp_library_stems)
        for platform_targets in rac.DEFAULT_MATRIX.platform_library_stems.values():
            matrix_targets.update(platform_targets)
        # The optional Vellum bridge archives are conditional in the install
        # rules but listed for darwin-arm64 in the matrix.
        matrix_targets -= {"pulp-vellum", "pulp-vellum-audio", "pulp-vellum-components", "pulp-vellum-scripted"}
        self.assertEqual(
            archive_targets,
            matrix_targets,
            "PULP_SDK_TARGETS archives and release_product_matrix.json drifted",
        )

    def test_optional_vellum_archive_is_conditional_in_installed_sdk_contract(self) -> None:
        text = INSTALL_RULES.read_text(encoding="utf-8")
        for optional in ("pulp-vellum", "pulp-vellum-audio", "pulp-vellum-components", "pulp-vellum-scripted"):
            with self.subTest(target=optional):
                self.assertTrue(conditional_sdk_target_append(text, optional))

    def test_optional_vellum_unconditional_append_after_endif_is_rejected(self) -> None:
        for optional in ("pulp-vellum", "pulp-vellum-audio", "pulp-vellum-components", "pulp-vellum-scripted"):
            with self.subTest(target=optional):
                text = f"if(TARGET {optional})\nendif()\nlist(APPEND PULP_SDK_TARGETS {optional})\n"
                self.assertFalse(conditional_sdk_target_append(text, optional))
                self.assertNotIn(optional, rac.DEFAULT_MATRIX.pulp_library_stems)

    def test_native_surface_is_expected_on_every_sdk_platform(self) -> None:
        # PulpInstallRules.cmake installs pulp-native wherever the target
        # exists, and integrations/pulp-native builds on every platform. The
        # union check above cannot see a platform that omits it.
        for platform in rac.DEFAULT_MATRIX.platforms:
            with self.subTest(platform=platform):
                self.assertIn(
                    "pulp-native",
                    rac.expected_pulp_libraries(platform, rac.DEFAULT_MATRIX),
                )

    def test_packaged_cli_products_match_release_matrix(self) -> None:
        runtime_members = {
            f"browser_capture/{line.strip()}"
            for line in IMPORT_DESIGN_RUNTIME_MANIFEST.read_text(
                encoding="utf-8"
            ).splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        }
        self.assertEqual(
            rac.DEFAULT_MATRIX.cli_binary_stems,
            {"pulp", "pulp-cpp", "pulp-import-design", "pulp-mcp"},
        )
        materialized_members = {
            rac.MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER,
            rac.MATERIALIZED_SOURCE_EMITTER_CLI_MEMBER,
            rac.MATERIALIZED_IDS_MAP_CLI_MEMBER,
        }
        self.assertEqual(
            rac.DEFAULT_MATRIX.common_cli_members,
            runtime_members | materialized_members | {"import-design/illustrator_to_svg.py"},
            "browser-capture runtime manifest and materialized contract matrix drifted",
        )
        self.assertEqual(
            rac.sdk_import_design_runtime_members(
                "linux-x64", rac.DEFAULT_MATRIX, VERSION
            ),
            {
                "pulp-sdk/bin/browser_capture-v1/"
                + member.removeprefix("browser_capture/")
                for member in runtime_members
            }
            | {"pulp-sdk/bin/" + member for member in materialized_members}
            | {"pulp-sdk/bin/import-design/illustrator_to_svg.py"}
            | {
                "pulp-sdk/bin/" + sibling
                for sibling in rac.MATERIALIZED_RUNTIME_SIBLING_CLI_MEMBERS
            }
            | {
                "pulp-sdk/bin/browser_capture-v1/node",
                "pulp-sdk/bin/browser_capture-v1/node.LICENSE",
            },
            "SDK importer runtime and release product matrix drifted",
        )

    def test_gpu_health_contract_is_required_from_its_release_floor(self) -> None:
        member = "pulp-sdk/share/pulp/contracts/gpu-health-result-v1.schema.json"
        self.assertNotIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.816.0"),
        )
        self.assertIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.817.0"),
        )

    def test_gpu_health_run_attestation_is_required_from_its_release_floor(self) -> None:
        member = (
            "pulp-sdk/share/pulp/contracts/"
            "gpu-health-run-attestation-v1.schema.json"
        )
        self.assertNotIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.827.2"),
        )
        self.assertIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.828.0"),
        )

    def test_gpu_health_run_attestation_verification_bundle_is_release_floored(self) -> None:
        members = {
            "pulp-sdk/share/pulp/contracts/"
            "gpu-health-run-attestation-verification-v1.schema.json",
            "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
            "verify_gpu_health_run_attestation.py",
            "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
            "gpu_health_contract.py",
            "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
            "json_schema_lite.py",
        }
        before = rac.required_sdk_members(
            "linux-x64", rac.DEFAULT_MATRIX, "0.827.2"
        )
        at_floor = rac.required_sdk_members(
            "linux-x64", rac.DEFAULT_MATRIX, "0.828.0"
        )
        self.assertTrue(members.isdisjoint(before))
        self.assertLessEqual(members, at_floor)

    def test_gpu_health_v2_contract_is_required_from_its_release_floor(self) -> None:
        member = "pulp-sdk/share/pulp/contracts/gpu-health-result-v2.schema.json"
        self.assertNotIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.827.2"),
        )
        self.assertIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.828.0"),
        )

    def test_threejs_runtime_is_required_from_its_release_floor(self) -> None:
        member = "pulp-sdk/share/pulp/threejs/build/three.webgpu.js"
        self.assertNotIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.818.0"),
        )
        self.assertIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.819.0"),
        )
        self.assertTrue(
            rac.THREEJS_RUNTIME_SDK_MEMBERS.issubset(
                rac.required_sdk_members(
                    "linux-x64", rac.DEFAULT_MATRIX, "0.819.0"
                )
            )
        )

    def test_gpu_health_read_contract_is_required_from_its_release_floor(self) -> None:
        member = (
            "pulp-sdk/share/pulp/contracts/"
            "gpu-health-read-result-v1.schema.json"
        )
        self.assertNotIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.818.0"),
        )
        self.assertIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.819.0"),
        )

    def test_gpu_dpr_contract_is_required_from_its_release_floor(self) -> None:
        v1 = "pulp-sdk/share/pulp/contracts/gpu-dpr-experiment-v1.schema.json"
        v2 = {
            "pulp-sdk/share/pulp/contracts/gpu-dpr-corpus-v2-template.json",
            "pulp-sdk/share/pulp/contracts/gpu-dpr-experiment-v2.schema.json",
            "pulp-sdk/share/pulp/contracts/gpu-dpr-live-verification-v1.schema.json",
            "pulp-sdk/share/pulp/contracts/gpu-vellum-package-terminal-v1.schema.json",
        }
        self.assertNotIn(
            v1, rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.818.0")
        )
        self.assertIn(
            v1, rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.819.0")
        )
        self.assertTrue(
            v2.isdisjoint(
                rac.required_sdk_members(
                    "linux-x64", rac.DEFAULT_MATRIX, "0.823.1"
                )
            )
        )
        self.assertTrue(
            v2.issubset(
                rac.required_sdk_members(
                    "linux-x64", rac.DEFAULT_MATRIX, "0.824.0"
                )
            )
        )

    def test_gpu_trace_human_review_contract_is_required_from_its_release_floor(self) -> None:
        member = (
            "pulp-sdk/share/pulp/contracts/"
            "gpu-trace-human-review-v1.schema.json"
        )
        self.assertNotIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.818.0"),
        )
        self.assertIn(
            member,
            rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, "0.819.0"),
        )

    def test_declared_matrix_selects_historical_cli_contracts(self) -> None:
        legacy = {"pulp", "pulp-cpp", "pulp-mcp", "libwgpu_native.dylib"}
        self.assertEqual(
            rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, "0.763.0"),
            legacy,
        )
        self.assertEqual(
            rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, "0.764.0"),
            {
                "pulp",
                "pulp-cpp",
                "pulp-import-design",
                "pulp-mcp",
                "libwgpu_native.dylib",
                *rac.PRE_DECLARATIVE_IMPORT_DESIGN_COMMON_CLI_MEMBERS,
            },
        )
        self.assertEqual(
            rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, "0.765.0"),
            {
                "pulp",
                "pulp-cpp",
                "pulp-import-design",
                "pulp-mcp",
                "libwgpu_native.dylib",
                *(
                    rac.DEFAULT_MATRIX.common_cli_members
                    - {
                        rac.MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER,
                        "import-design/illustrator_to_svg.py",
                    }
                ),
            },
        )

    def test_legacy_product_matrix_selects_versioned_cli_contract(self) -> None:
        legacy_doc = json.loads(
            rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8")
        )
        legacy_doc.pop("cli_binary_stems")
        legacy_doc.pop("common_cli_members")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            path = root / "release_product_matrix.json"
            path.write_text(json.dumps(legacy_doc), encoding="utf-8")
            matrix = rac.ProductMatrix.load(path)
            cli_path = root / rac.cli_asset_name("darwin-arm64")
            write_archive(
                cli_path,
                set(rac.cli_members("darwin-arm64", matrix, "0.764.0")),
                as_zip=False,
            )
            rac.verify_cli_archive(
                cli_path, "darwin-arm64", "0.764.0", matrix
            )

        self.assertEqual(matrix.cli_binary_stems, {"pulp", "pulp-cpp", "pulp-mcp"})
        self.assertEqual(matrix.common_cli_members, set())
        self.assertEqual(
            rac.cli_members("darwin-arm64", matrix, "0.763.0"),
            {"pulp", "pulp-cpp", "pulp-mcp", "libwgpu_native.dylib"},
        )
        self.assertEqual(
            rac.cli_members("darwin-arm64", matrix, "0.764.0"),
            {
                "pulp",
                "pulp-cpp",
                "pulp-import-design",
                "pulp-mcp",
                "libwgpu_native.dylib",
                *rac.PRE_DECLARATIVE_IMPORT_DESIGN_COMMON_CLI_MEMBERS,
            },
        )

    def test_windows_library_matrix_tracks_skia_availability(self) -> None:
        self.assertIn(
            "pulp-bundled-fonts",
            rac.expected_pulp_libraries("windows-x64", rac.DEFAULT_MATRIX),
        )
        self.assertIn(
            "pulp-bundled-fonts",
            rac.expected_pulp_libraries("windows-arm64", rac.DEFAULT_MATRIX),
        )

    def test_windows_with_vellums_ui_trades_pulps_ui_libraries_for_the_bridge(self) -> None:
        bridge = {"pulp-vellum", "pulp-vellum-audio", "pulp-vellum-components", "pulp-vellum-scripted"}
        for platform in ("windows-x64", "windows-arm64"):
            with self.subTest(platform=platform):
                own = rac.expected_pulp_libraries(platform, rac.DEFAULT_MATRIX)
                served = rac.expected_pulp_libraries(platform, rac.DEFAULT_MATRIX, ui_from_vellum=True)
                # Off is what the release builds: nothing of the bridge is expected there.
                self.assertFalse(own & bridge)
                self.assertEqual(served - own, bridge)
                self.assertEqual(own - served, own & rac.DEFAULT_MATRIX.ui_from_vellum_absent_library_stems)
                self.assertIn("pulp-sdk/lib/pulp-vellum.lib",
                              rac.required_sdk_members(platform, ui_from_vellum=True))

    def test_platform_cli_members_are_required_only_on_the_selected_leg(self) -> None:
        platform = "windows-arm64"
        runtime = "vellum-runtime.dll"
        shared = "vellum-resource.dat"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            document = json.loads(rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
            document["platform_cli_members"] = {"windows": [shared], platform: [runtime]}
            path = root / "matrix.json"
            path.write_text(json.dumps(document), encoding="utf-8")
            matrix = rac.ProductMatrix.load(path)

            cli, _ = make_platform(root, platform)
            archive = root / rac.cli_asset_name(platform)
            write_archive(archive, cli | {shared}, as_zip=True, platform=platform)
            with self.assertRaisesRegex(rac.ContentError, r"missing=.*vellum-runtime\.dll"):
                rac.verify_cli_archive(archive, platform, VERSION, matrix)
            write_archive(archive, cli | {shared, runtime}, as_zip=True, platform=platform)
            rac.verify_cli_archive(archive, platform, VERSION, matrix)

            other = "windows-x64"
            cli, _ = make_platform(root, other)
            archive = root / rac.cli_asset_name(other)
            write_archive(archive, cli | {shared}, as_zip=True, platform=other)
            rac.verify_cli_archive(archive, other, VERSION, matrix)

    def test_platform_sdk_members_are_required_only_on_the_selected_leg(self) -> None:
        platform = "linux-x64"
        runtime = "pulp-sdk/lib/libyogacore.so"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            document = json.loads(rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
            document["platform_sdk_members"][platform] = [runtime]
            path = root / "matrix.json"
            path.write_text(json.dumps(document), encoding="utf-8")
            matrix = rac.ProductMatrix.load(path)

            _, sdk = make_platform(root, platform)
            archive = root / rac.sdk_asset_name(platform)
            with self.assertRaisesRegex(
                rac.ContentError, r"missing SDK product.*libyogacore\.so"
            ):
                rac.verify_sdk_archive(archive, platform, VERSION, SOURCE_SHA, matrix)
            write_archive(archive, sdk | {runtime}, as_zip=False, platform=platform)
            rac.verify_sdk_archive(archive, platform, VERSION, SOURCE_SHA, matrix)

            other = "linux-arm64"
            make_platform(root, other)
            rac.verify_sdk_archive(
                root / rac.sdk_asset_name(other), other, VERSION, SOURCE_SHA, matrix
            )

    def test_historical_darwin_member_list_matches_platform_map(self) -> None:
        document = json.loads(rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
        document["darwin_sdk_members"] = document.pop("platform_sdk_members")["darwin"]
        del document["platform_cli_members"]
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "historical-matrix.json"
            path.write_text(json.dumps(document), encoding="utf-8")
            matrix = rac.ProductMatrix.load(path)
            for platform in matrix.platforms:
                with self.subTest(platform=platform):
                    sdk_members = rac.required_sdk_members(
                        platform, rac.DEFAULT_MATRIX, VERSION
                    )
                    self.assertEqual(
                        "pulp-sdk/lib/libausdk.a" in sdk_members,
                        platform.startswith("darwin-"),
                    )
                    self.assertEqual(
                        rac.required_sdk_members(platform, matrix, VERSION),
                        sdk_members,
                    )
                    self.assertEqual(
                        rac.cli_members(platform, matrix, VERSION),
                        rac.cli_members(platform, rac.DEFAULT_MATRIX, VERSION),
                    )

    def test_ambiguous_sdk_member_fields_fail_before_archive_verification(self) -> None:
        for platform_members in ({}, {"darwin": ["pulp-sdk/lib/libausdk.a"]}):
            with self.subTest(platform_members=platform_members), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                document = json.loads(rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
                document["darwin_sdk_members"] = document["platform_sdk_members"]["darwin"]
                document["platform_sdk_members"] = platform_members
                path = root / "matrix.json"
                path.write_text(json.dumps(document), encoding="utf-8")
                stderr = io.StringIO()
                with (
                    mock.patch.object(rac, "verify_platform") as verify,
                    mock.patch.object(sys, "stderr", stderr),
                    mock.patch.object(sys, "stdout", io.StringIO()),
                ):
                    status = rac.main([
                        str(root), "--platform", "darwin-arm64", "--version", VERSION,
                        "--source-sha", SOURCE_SHA, "--matrix", str(path),
                    ])
                self.assertEqual(status, 1)
                verify.assert_not_called()
                self.assertRegex(stderr.getvalue(), r"darwin_sdk_members.*platform_sdk_members")

    def test_repeated_matrix_keys_fail_before_requirements_can_be_dropped(self) -> None:
        text = rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8")
        family = '"platform_sdk_members": {\n        "darwin": ['
        self.assertIn(family, text)
        repeated = {
            "family key": text.replace(
                family, family.replace('"darwin": [', '"darwin": [], "darwin": ['), 1
            ),
            "map field": text.replace(
                '"platform_sdk_members":',
                '"platform_sdk_members": {}, "platform_sdk_members":',
                1,
            ),
        }
        for name, body in repeated.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "matrix.json"
                path.write_text(body, encoding="utf-8")
                with self.assertRaisesRegex(rac.ContentError, "duplicate key"):
                    rac.ProductMatrix.load(path)

    def test_darwin_sdk_coverage_cannot_be_omitted_or_emptied(self) -> None:
        for name, members in (
            ("omitted", {"linux": ["pulp-sdk/lib/x.so"]}),
            ("empty family", {"darwin": []}),
        ):
            with self.subTest(name), tempfile.TemporaryDirectory() as td:
                document = json.loads(rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
                document["platform_sdk_members"] = members
                path = Path(td) / "matrix.json"
                path.write_text(json.dumps(document), encoding="utf-8")
                with self.assertRaisesRegex(rac.ContentError, "no SDK members declared for darwin-"):
                    rac.ProductMatrix.load(path)

    def test_platform_member_maps_reject_invalid_entries(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "matrix.json"
            for field in ("platform_cli_members", "platform_sdk_members"):
                for value in ({"linux-typo": ["file"]}, {"linux": "file"}, []):
                    with self.subTest(field=field, value=value):
                        document = json.loads(
                            rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8")
                        )
                        document[field] = value
                        path.write_text(json.dumps(document), encoding="utf-8")
                        with self.assertRaisesRegex(rac.ContentError, field):
                            rac.ProductMatrix.load(path)

    def test_complete_windows_x64_matrix_passes_with_bundled_fonts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _cli, sdk = make_platform(root, "windows-x64")
            self.assertIn("pulp-sdk/lib/pulp-bundled-fonts.lib", sdk)
            rac.verify_platform(
                root, "windows-x64", VERSION, SOURCE_SHA, native_signatures=False
            )

    def test_complete_windows_arm64_matrix_passes_with_bundled_fonts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _cli, sdk = make_platform(root, "windows-arm64")
            self.assertIn("pulp-sdk/lib/pulp-bundled-fonts.lib", sdk)
            rac.verify_platform(
                root, "windows-arm64", VERSION, SOURCE_SHA,
                native_signatures=False,
            )

    def test_negative_control_windows_x64_requires_bundled_fonts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _cli, sdk = make_platform(root, "windows-x64")
            sdk.remove("pulp-sdk/lib/pulp-bundled-fonts.lib")
            write_archive(
                root / rac.sdk_asset_name("windows-x64"),
                sdk,
                as_zip=True,
                platform="windows-x64",
            )
            with self.assertRaisesRegex(rac.ContentError, "pulp-bundled-fonts"):
                rac.verify_platform(
                    root, "windows-x64", VERSION, SOURCE_SHA,
                    native_signatures=False,
                )

    def test_negative_control_windows_arm64_requires_bundled_fonts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _cli, sdk = make_platform(root, "windows-arm64")
            sdk.remove("pulp-sdk/lib/pulp-bundled-fonts.lib")
            write_archive(
                root / rac.sdk_asset_name("windows-arm64"),
                sdk,
                as_zip=True,
                platform="windows-arm64",
            )
            with self.assertRaisesRegex(rac.ContentError, "missing SDK product.*pulp-bundled-fonts"):
                rac.verify_platform(
                    root, "windows-arm64", VERSION, SOURCE_SHA,
                    native_signatures=False,
                )

    def test_negative_control_missing_format_library_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove("pulp-sdk/lib/libpulp-format.a")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "libpulp-format"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_attestation_verification_member_fires(self) -> None:
        members = (
            "pulp-sdk/share/pulp/contracts/"
            "gpu-health-run-attestation-verification-v1.schema.json",
            "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
            "verify_gpu_health_run_attestation.py",
            "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
            "gpu_health_contract.py",
            "pulp-sdk/share/pulp/gpu-health-run-attestation-verifier/"
            "json_schema_lite.py",
        )
        for member in members:
            with self.subTest(member=member), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                sdk = set(
                    rac.required_sdk_members(
                        "linux-x64", rac.DEFAULT_MATRIX, "0.828.0"
                    )
                )
                sdk.remove(member)
                path = root / rac.sdk_asset_name("linux-x64")
                write_archive(path, sdk, as_zip=False, platform="linux-x64")
                with self.assertRaisesRegex(rac.ContentError, Path(member).name):
                    rac.verify_sdk_archive(
                        path, "linux-x64", "0.828.0", SOURCE_SHA,
                        rac.DEFAULT_MATRIX,
                    )

    def test_negative_control_stale_vanished_target_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "darwin-arm64")
            sdk.add("pulp-sdk/lib/libpulp-retired-target.a")
            write_archive(
                root / rac.cli_asset_name("darwin-arm64"),
                cli,
                as_zip=False,
                platform="darwin-arm64",
            )
            write_archive(
                root / rac.sdk_asset_name("darwin-arm64"),
                sdk,
                as_zip=False,
                platform="darwin-arm64",
            )
            with self.assertRaisesRegex(rac.ContentError, "retired-target"):
                rac.verify_platform(
                    root, "darwin-arm64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_rejects_development_vellum_runtime(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sdk = set(
                rac.required_sdk_members(
                    "darwin-arm64", rac.DEFAULT_MATRIX, VERSION
                )
            )
            sdk.add(rac.VELLUM_D15_DEVELOPMENT_RUNTIME_MEMBER)
            path = root / rac.sdk_asset_name("darwin-arm64")
            write_archive(
                path, sdk, as_zip=False, platform="darwin-arm64"
            )
            with self.assertRaisesRegex(
                rac.ContentError, "development-only Vellum D15 runtime"
            ):
                rac.verify_sdk_archive(
                    path, "darwin-arm64", VERSION, SOURCE_SHA,
                    rac.DEFAULT_MATRIX,
                )

    def test_negative_control_unexpected_cli_payload_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, "linux-x64")
            cli.add("stale-plugin.vst3")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "stale-plugin"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_rejects_missing_materialized_binding_contract(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli = set(rac.cli_members("linux-x64", rac.DEFAULT_MATRIX, VERSION))
            cli.remove(rac.MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER)
            path = root / rac.cli_asset_name("linux-x64")
            write_archive(path, cli, as_zip=False, platform="linux-x64")
            with self.assertRaisesRegex(rac.ContentError, "missing=.*materialized_binding_contract"):
                rac.verify_cli_archive(path, "linux-x64", VERSION)

    def test_negative_control_rejects_sdk_without_materialized_binding_contract(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sdk = set(rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, VERSION))
            sdk.remove("pulp-sdk/bin/" + rac.MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER)
            path = root / rac.sdk_asset_name("linux-x64")
            write_archive(path, sdk, as_zip=False, platform="linux-x64")
            with self.assertRaisesRegex(rac.ContentError, "missing SDK product.*materialized_binding_contract"):
                rac.verify_sdk_archive(path, "linux-x64", VERSION, SOURCE_SHA)

    def test_negative_control_rejects_pre_floor_sdk_broker(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            matrix = replace(rac.DEFAULT_MATRIX, control_broker_floor="10.0.0")
            sdk = set(
                rac.required_sdk_members("darwin-arm64", matrix, VERSION)
            )
            sdk.add(rac.CONTROL_BROKER_SDK_MEMBER)
            path = root / rac.sdk_asset_name("darwin-arm64")
            write_archive(
                path, sdk, as_zip=False, platform="darwin-arm64"
            )

            with self.assertRaisesRegex(rac.ContentError, "stale pre-floor"):
                rac.verify_sdk_archive(
                    path, "darwin-arm64", VERSION, SOURCE_SHA, matrix
                )

    def test_negative_control_rejects_pre_floor_sdk_standalone_host(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            matrix = replace(
                rac.DEFAULT_MATRIX, control_standalone_host_floor="10.0.0"
            )
            sdk = set(rac.required_sdk_members("darwin-arm64", matrix, VERSION))
            sdk.update(
                {
                    rac.CONTROL_STANDALONE_HOST_SDK_MEMBER,
                    rac.CONTROL_STANDALONE_HOST_SDK_MANIFEST,
                }
            )
            path = root / rac.sdk_asset_name("darwin-arm64")
            write_archive(path, sdk, as_zip=False, platform="darwin-arm64")

            with self.assertRaisesRegex(rac.ContentError, "stale pre-floor"):
                rac.verify_sdk_archive(
                    path, "darwin-arm64", VERSION, SOURCE_SHA, matrix
                )

    def test_negative_control_rejects_executable_standalone_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli = set(rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, VERSION))
            path = root / rac.cli_asset_name("darwin-arm64")
            write_archive(
                path,
                cli,
                as_zip=False,
                platform="darwin-arm64",
                mode_overrides={rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST: 0o700},
            )

            with self.assertRaisesRegex(rac.ContentError, "mode is 0o700"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION)

    def test_negative_control_rejects_malformed_standalone_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli = set(rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, VERSION))
            path = root / rac.cli_asset_name("darwin-arm64")
            original_member_payload = member_payload
            with mock.patch(
                __name__ + ".member_payload",
                side_effect=lambda name, platform="linux-x64": (
                    b"{not-json"
                    if name == rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST
                    else original_member_payload(name, platform)
                ),
            ):
                write_archive(path, cli, as_zip=False, platform="darwin-arm64")

            with self.assertRaisesRegex(rac.ContentError, "invalid Standalone host manifest"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION)

    def test_negative_control_rejects_stale_standalone_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli = set(rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, VERSION))
            path = root / rac.cli_asset_name("darwin-arm64")
            original_member_payload = member_payload

            def stale_payload(name: str, platform: str = "linux-x64") -> bytes:
                if name != rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST:
                    return original_member_payload(name, platform)
                document = json.loads(standalone_manifest_payload())
                document["registry_digest"] = "0" * 64
                return rac._canonical_standalone_manifest(document)

            with mock.patch(__name__ + ".member_payload", side_effect=stale_payload):
                write_archive(path, cli, as_zip=False, platform="darwin-arm64")

            with self.assertRaisesRegex(rac.ContentError, "manifest contract"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION)

    def test_selected_source_registry_digest_overrides_checkout(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli = set(rac.cli_members("darwin-arm64", rac.DEFAULT_MATRIX, VERSION))
            path = root / rac.cli_asset_name("darwin-arm64")
            write_archive(path, cli, as_zip=False, platform="darwin-arm64")

            with self.assertRaisesRegex(rac.ContentError, "manifest contract"):
                rac.verify_cli_archive(
                    path,
                    "darwin-arm64",
                    VERSION,
                    rac.DEFAULT_MATRIX,
                    "0" * 64,
                )

    def test_negative_control_rejects_tampered_standalone_host_binding(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sdk = set(rac.required_sdk_members("darwin-arm64", rac.DEFAULT_MATRIX, VERSION))
            path = root / rac.sdk_asset_name("darwin-arm64")
            original_member_payload = member_payload

            def tampered_payload(name: str, platform: str = "linux-x64") -> bytes:
                if name == rac.CONTROL_STANDALONE_HOST_SDK_MEMBER:
                    return standalone_host_payload().replace(
                        b"PULP_CONTROL_MANIFEST_SHA256_", b"TAMPERED_MANIFEST_SHA256_"
                    )
                return original_member_payload(name, platform)

            with mock.patch(__name__ + ".member_payload", side_effect=tampered_payload):
                write_archive(path, sdk, as_zip=False, platform="darwin-arm64")

            with self.assertRaisesRegex(rac.ContentError, "binding mismatch"):
                rac.verify_sdk_archive(
                    path, "darwin-arm64", VERSION, SOURCE_SHA, rac.DEFAULT_MATRIX
                )

    def test_negative_control_invalid_signature_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "darwin-arm64")
            failed = mock.Mock(returncode=1, stdout="", stderr="invalid signature")
            with mock.patch.object(rac.sys, "platform", "darwin"), mock.patch.object(
                rac.subprocess, "run", return_value=failed
            ):
                with self.assertRaisesRegex(rac.ContentError, "invalid signature"):
                    rac.verify_native_macos_signatures(
                        root, "darwin-arm64", VERSION
                    )

    def test_negative_control_wrong_version_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            # Build the archive at the current floor, then remove the newer
            # Illustrator helper so the verifier reaches the version-bound
            # provenance check rather than rejecting a deliberately stale
            # payload as an unexpected member first.
            cli.remove("import-design/illustrator_to_svg.py")
            sdk.remove("pulp-sdk/bin/import-design/illustrator_to_svg.py")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "expected '1.2.3'"):
                rac.verify_platform(
                    root, "linux-x64", "1.2.3", SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_provenance_fires_at_new_floor(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove("pulp-sdk/sdk-provenance.json")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "sdk-provenance.json"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_installed_build_info_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _cli, sdk = make_platform(root, "linux-x64")
            sdk.remove("pulp-sdk/include/pulp/runtime/build_info.hpp")
            write_archive(
                root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False
            )
            with self.assertRaisesRegex(rac.ContentError, "build_info.hpp"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_tampered_installed_build_info_fires(self) -> None:
        member = "pulp-sdk/include/pulp/runtime/build_info.hpp"
        mutations = {
            "dirty": member_payload(member).replace(
                b"kGitDirty = false", b"kGitDirty = true"
            ),
            "build type": member_payload(member).replace(
                b'kBuildType = "Release"', b'kBuildType = "Debug"'
            ),
            "version": member_payload(member).replace(
                b'kSdkVersion = "9.8.7"', b'kSdkVersion = "1.2.3"'
            ),
            "source SHA": member_payload(member).replace(
                b'kGitSha = "aaaaaaa"', b'kGitSha = "bbbbbbb"'
            ),
        }
        for name, payload in mutations.items():
            with self.subTest(name=name), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                _cli, sdk = make_platform(root, "linux-x64")
                write_archive(
                    root / rac.sdk_asset_name("linux-x64"),
                    sdk,
                    as_zip=False,
                    platform="linux-x64",
                    payload_overrides={member: payload},
                )
                with self.assertRaisesRegex(
                    rac.ContentError, "unsafe installed build_info.hpp"
                ):
                    rac.verify_platform(
                        root,
                        "linux-x64",
                        VERSION,
                        SOURCE_SHA,
                        native_signatures=False,
                    )

    def test_negative_control_missing_capability_handoff_fires_at_new_floor(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove("pulp-sdk/share/pulp/agent-capability-handoff.json")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(
                rac.ContentError, "agent-capability-handoff.json"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_gpu_health_contract_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove(
                "pulp-sdk/share/pulp/contracts/gpu-health-result-v1.schema.json"
            )
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(
                rac.ContentError, "gpu-health-result-v1.schema.json"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_gpu_health_v2_contract_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove(
                "pulp-sdk/share/pulp/contracts/gpu-health-result-v2.schema.json"
            )
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(
                rac.ContentError, "gpu-health-result-v2.schema.json"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_gpu_health_run_attestation_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove(
                "pulp-sdk/share/pulp/contracts/"
                "gpu-health-run-attestation-v1.schema.json"
            )
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(
                rac.ContentError, "gpu-health-run-attestation-v1.schema.json"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_gpu_probe_contract_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove(
                "pulp-sdk/share/pulp/contracts/gpu-probe-result-v1.schema.json"
            )
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(
                rac.ContentError, "gpu-probe-result-v1.schema.json"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_gpu_recipe_catalog_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove("pulp-sdk/share/pulp/gpu-recipes.yaml")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "gpu-recipes.yaml"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_corrupt_gpu_recipe_catalog_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            member = "pulp-sdk/share/pulp/gpu-recipes.yaml"
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(
                root / rac.sdk_asset_name("linux-x64"),
                sdk,
                as_zip=False,
                payload_overrides={member: b"corrupt\n"},
            )
            with self.assertRaisesRegex(rac.ContentError, "selected release catalog digest"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_crlf_gpu_recipe_catalog_fires(self) -> None:
        # The exact v0.832.0 Windows failure, as a unit test. Git for Windows
        # defaults core.autocrlf=true, so a checkout rewrites every LF to CRLF
        # and the catalog hashes to bytes no pin can describe — while the same
        # commit passes on Linux. Feed the verifier the CRLF form of the real
        # source file and require it to reject it.
        source = ROOT / "docs/status/gpu-recipes.yaml"
        lf_bytes = source.read_bytes()
        crlf_bytes = lf_bytes.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
        # Guard the fixture itself: if the checked-in file ever stops being LF,
        # this test would compare a value to itself and pass forever.
        self.assertNotIn(b"\r\n", lf_bytes)
        self.assertNotEqual(crlf_bytes, lf_bytes)
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            member = "pulp-sdk/share/pulp/gpu-recipes.yaml"
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(
                root / rac.sdk_asset_name("linux-x64"),
                sdk,
                as_zip=False,
                payload_overrides={member: crlf_bytes},
            )
            with self.assertRaisesRegex(
                rac.ContentError, "selected release catalog digest"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_lf_gpu_recipe_catalog_passes(self) -> None:
        # Positive control for the CRLF test above: the identical archive built
        # with upstream LF bytes must VERIFY. Without this, a verifier that
        # rejected every archive would satisfy the negative test.
        source = ROOT / "docs/status/gpu-recipes.yaml"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            member = "pulp-sdk/share/pulp/gpu-recipes.yaml"
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(
                root / rac.sdk_asset_name("linux-x64"),
                sdk,
                as_zip=False,
                payload_overrides={member: source.read_bytes()},
            )
            rac.verify_platform(
                root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
            )

    def test_gpu_recipe_catalog_matrix_digests_match_source(self) -> None:
        sources = {
            "pulp-sdk/share/pulp/gpu-recipes.yaml": ROOT
            / "docs/status/gpu-recipes.yaml",
            "pulp-sdk/share/pulp/gpu-recipes.schema.json": ROOT
            / "docs/status/gpu-recipes.schema.json",
        }
        self.assertEqual(set(rac.DEFAULT_MATRIX.gpu_recipe_catalog_sha256), set(sources))
        for member, source in sources.items():
            self.assertEqual(
                rac.DEFAULT_MATRIX.gpu_recipe_catalog_sha256[member],
                hashlib.sha256(source.read_bytes()).hexdigest(),
            )

    def test_selected_release_matrix_owns_gpu_recipe_catalog_digests(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            selected_payloads = {
                "pulp-sdk/share/pulp/gpu-recipes.yaml": b"selected-tag-catalog\n",
                "pulp-sdk/share/pulp/gpu-recipes.schema.json": b"selected-tag-schema\n",
            }
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(
                root / rac.sdk_asset_name("linux-x64"),
                sdk,
                as_zip=False,
                payload_overrides=selected_payloads,
            )

            matrix_document = json.loads(
                rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8")
            )
            matrix_document["gpu_recipe_catalog_sha256"] = {
                member: hashlib.sha256(payload).hexdigest()
                for member, payload in selected_payloads.items()
            }
            selected_matrix_path = root / "selected-tag-product-matrix.json"
            selected_matrix_path.write_text(
                json.dumps(matrix_document), encoding="utf-8"
            )

            self.assertEqual(
                rac.main(
                    [
                        str(root),
                        "--platform",
                        "linux-x64",
                        "--version",
                        VERSION,
                        "--source-sha",
                        SOURCE_SHA,
                        "--matrix",
                        str(selected_matrix_path),
                    ]
                ),
                0,
            )
            with self.assertRaisesRegex(
                rac.ContentError, "selected release catalog digest"
            ):
                rac.verify_platform(
                    root,
                    "linux-x64",
                    VERSION,
                    SOURCE_SHA,
                    native_signatures=False,
                )

    def test_negative_control_missing_gpu_dpr_contract_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove(
                "pulp-sdk/share/pulp/contracts/gpu-dpr-experiment-v1.schema.json"
            )
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(
                rac.ContentError, "gpu-dpr-experiment-v1.schema.json"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_gpu_dpr_v2_contract_fires(self) -> None:
        members = {
            "gpu-dpr-corpus-v2-template.json",
            "gpu-dpr-experiment-v2.schema.json",
            "gpu-dpr-live-verification-v1.schema.json",
            "gpu-vellum-package-terminal-v1.schema.json",
        }
        for filename in members:
            with self.subTest(filename=filename), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                cli, sdk = make_platform(root, "linux-x64")
                sdk.remove(f"pulp-sdk/share/pulp/contracts/{filename}")
                write_archive(
                    root / rac.cli_asset_name("linux-x64"), cli, as_zip=False
                )
                write_archive(
                    root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False
                )
                with self.assertRaisesRegex(rac.ContentError, filename):
                    rac.verify_platform(
                        root,
                        "linux-x64",
                        VERSION,
                        SOURCE_SHA,
                        native_signatures=False,
                    )

    def test_negative_control_missing_gpu_health_read_contract_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove(
                "pulp-sdk/share/pulp/contracts/"
                "gpu-health-read-result-v1.schema.json"
            )
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(
                rac.ContentError, "gpu-health-read-result-v1.schema.json"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_threejs_runtime_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove("pulp-sdk/share/pulp/threejs/build/three.webgpu.js")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "three.webgpu.js"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_missing_sdk_importer_runtime_fires_at_new_floor(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.remove("pulp-sdk/bin/browser_capture-v1/capture.mjs")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "browser_capture-v1/capture.mjs"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_stale_sdk_importer_runtime_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            runtime_member = "pulp-sdk/bin/browser_capture-v1/capture.mjs"
            handoff_member = "pulp-sdk/share/pulp/agent-capability-handoff.json"
            original_payload = member_payload
            stamped_handoff = original_payload(handoff_member, "linux-x64")

            def stale_runtime_payload(
                name: str, platform: str = "linux-x64"
            ) -> bytes:
                if name == handoff_member:
                    return stamped_handoff
                if name == runtime_member:
                    return b"stale browser runtime"
                return original_payload(name, platform)

            with mock.patch(
                __name__ + ".member_payload", side_effect=stale_runtime_payload
            ):
                write_archive(sdk_path, members, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "runtime sha256"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_cli_source_runtime_bytes_are_verified(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            platform = "linux-x64"
            path = root / rac.cli_asset_name(platform)
            members = set(rac.cli_members(platform, rac.DEFAULT_MATRIX, VERSION))
            source_payloads = {
                member: rac.cli_runtime_source_path(member, ROOT).read_bytes()
                for member in members
                if rac.cli_runtime_source_path(member, ROOT) is not None
            }
            write_archive(
                path,
                members,
                as_zip=False,
                platform=platform,
                payload_overrides=source_payloads,
            )
            rac.verify_cli_archive(
                path,
                platform,
                VERSION,
                source_root=ROOT,
            )

            stale_member = next(iter(source_payloads))
            source_payloads[stale_member] = b"stale CLI runtime bytes"
            write_archive(
                path,
                members,
                as_zip=False,
                platform=platform,
                payload_overrides=source_payloads,
            )
            with self.assertRaisesRegex(rac.ContentError, "CLI runtime sha256 mismatch"):
                rac.verify_cli_archive(
                    path,
                    platform,
                    VERSION,
                    source_root=ROOT,
                )

    def test_negative_control_unexpected_sdk_importer_runtime_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, sdk = make_platform(root, "linux-x64")
            sdk.add("pulp-sdk/bin/browser_capture-v1/stale.mjs")
            write_archive(root / rac.cli_asset_name("linux-x64"), cli, as_zip=False)
            write_archive(root / rac.sdk_asset_name("linux-x64"), sdk, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "stale_or_unexpected"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_unsafe_provenance_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            original_payload = member_payload

            def unsafe_payload(name: str, platform: str = "linux-x64") -> bytes:
                if name == "pulp-sdk/sdk-provenance.json":
                    marker = json.loads(original_payload(name, platform))
                    marker["features"]["inspector"] = False
                    return json.dumps(marker).encode()
                return original_payload(name, platform)

            with mock.patch(__name__ + ".member_payload", side_effect=unsafe_payload):
                write_archive(sdk_path, members, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "unsafe SDK provenance"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_provenance_carrying_tracing_off_is_accepted(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            original_payload = member_payload

            def traced_off_payload(name: str, platform: str = "linux-x64") -> bytes:
                if name == "pulp-sdk/sdk-provenance.json":
                    marker = json.loads(original_payload(name, platform))
                    marker["features"]["tracing"] = False
                    return json.dumps(marker).encode()
                return original_payload(name, platform)

            with mock.patch(__name__ + ".member_payload", side_effect=traced_off_payload):
                write_archive(sdk_path, members, as_zip=False)
            rac.verify_platform(
                root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
            )

    def test_negative_control_provenance_claiming_bridge_exec_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            original_payload = member_payload

            def bridge_exec_payload(name: str, platform: str = "linux-x64") -> bytes:
                if name == "pulp-sdk/sdk-provenance.json":
                    marker = json.loads(original_payload(name, platform))
                    marker["features"]["bridge_exec"] = True
                    return json.dumps(marker).encode()
                return original_payload(name, platform)

            # Control: the same marker with the key present and false is accepted,
            # so the rejection below is the value and not the key's presence.
            def bridge_exec_off_payload(name: str, platform: str = "linux-x64") -> bytes:
                if name == "pulp-sdk/sdk-provenance.json":
                    marker = json.loads(original_payload(name, platform))
                    marker["features"]["bridge_exec"] = False
                    return json.dumps(marker).encode()
                return original_payload(name, platform)

            with mock.patch(__name__ + ".member_payload", side_effect=bridge_exec_off_payload):
                write_archive(sdk_path, members, as_zip=False)
            rac.verify_platform(
                root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
            )

            with mock.patch(__name__ + ".member_payload", side_effect=bridge_exec_payload):
                write_archive(sdk_path, members, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "unsafe SDK provenance"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_provenance_claiming_a_development_profile_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            original_payload = member_payload

            def profile_payload(profile: str):
                def payload(name: str, platform: str = "linux-x64") -> bytes:
                    if name == "pulp-sdk/sdk-provenance.json":
                        marker = json.loads(original_payload(name, platform))
                        marker["build_profile"] = profile
                        return json.dumps(marker).encode()
                    return original_payload(name, platform)
                return payload

            # Control: the key present and `release` is accepted, so the
            # rejection below is the value and not the key's presence.
            with mock.patch(__name__ + ".member_payload", side_effect=profile_payload("release")):
                write_archive(sdk_path, members, as_zip=False)
            rac.verify_platform(
                root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
            )

            with mock.patch(__name__ + ".member_payload", side_effect=profile_payload("dev")):
                write_archive(sdk_path, members, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "unsafe SDK provenance.*build_profile"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_provenance_claiming_tracing_on_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            original_payload = member_payload

            def traced_on_payload(name: str, platform: str = "linux-x64") -> bytes:
                if name == "pulp-sdk/sdk-provenance.json":
                    marker = json.loads(original_payload(name, platform))
                    marker["features"]["tracing"] = True
                    return json.dumps(marker).encode()
                return original_payload(name, platform)

            with mock.patch(__name__ + ".member_payload", side_effect=traced_on_payload):
                write_archive(sdk_path, members, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "unsafe SDK provenance"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_wrong_provenance_commit_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            with self.assertRaisesRegex(rac.ContentError, "source_git_sha"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, "b" * 40, native_signatures=False
                )

    def test_negative_control_wrong_handoff_sdk_sha_fires(self) -> None:
        self._assert_mutated_handoff_rejected(
            lambda document: document.__setitem__("sdk_source_sha", "b" * 40),
            "sdk_source_sha",
        )

    def test_negative_control_wrong_handoff_importer_hash_fires(self) -> None:
        self._assert_mutated_handoff_rejected(
            lambda document: document["importer"].__setitem__("sha256", "b" * 64),
            "importer sha256",
        )

    def test_negative_control_wrong_handoff_capability_hash_fires(self) -> None:
        self._assert_mutated_handoff_rejected(
            lambda document: document["agent_capabilities"].__setitem__(
                "sha256", "b" * 64
            ),
            "capability sha256",
        )

    def test_negative_control_substituted_capability_schema_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            original_payload = member_payload
            changed_capabilities = b'{"unexpected":true}'

            def substituted_payload(
                name: str, platform: str = "linux-x64"
            ) -> bytes:
                if name == "pulp-sdk/share/pulp/agent-capabilities.json":
                    return changed_capabilities
                if name == "pulp-sdk/share/pulp/agent-capabilities.schema.json":
                    return b'{"type":"object"}'
                payload = original_payload(name, platform)
                if name == "pulp-sdk/share/pulp/agent-capability-handoff.json":
                    document = json.loads(payload)
                    document["agent_capabilities"]["sha256"] = hashlib.sha256(
                        changed_capabilities
                    ).hexdigest()
                    document["agent_capabilities"]["content"] = json.loads(
                        changed_capabilities
                    )
                    return json.dumps(document).encode()
                return payload

            with mock.patch(
                __name__ + ".member_payload", side_effect=substituted_payload
            ):
                write_archive(sdk_path, members, as_zip=False)
            with self.assertRaisesRegex(
                rac.ContentError, "agent_capabilities schema sha256"
            ):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA,
                    native_signatures=False,
                )

    def _assert_mutated_handoff_rejected(self, mutate, message: str) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            original_payload = member_payload

            def mutated_payload(name: str, platform: str = "linux-x64") -> bytes:
                payload = original_payload(name, platform)
                if name == "pulp-sdk/share/pulp/agent-capability-handoff.json":
                    document = json.loads(payload)
                    mutate(document)
                    return json.dumps(document).encode()
                return payload

            with mock.patch(
                __name__ + ".member_payload", side_effect=mutated_payload
            ):
                write_archive(sdk_path, members, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, message):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_wrong_provenance_platform_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "linux-x64")
            sdk_path = root / rac.sdk_asset_name("linux-x64")
            with rac.Archive(sdk_path) as archive:
                members = set(archive.members)
            original_payload = member_payload

            def wrong_platform_payload(
                name: str, platform: str = "linux-x64"
            ) -> bytes:
                if name == "pulp-sdk/sdk-provenance.json":
                    marker = json.loads(original_payload(name, platform))
                    marker["platform"] = "darwin-arm64"
                    return json.dumps(marker).encode()
                return original_payload(name, platform)

            with mock.patch(
                __name__ + ".member_payload", side_effect=wrong_platform_payload
            ):
                write_archive(sdk_path, members, as_zip=False)
            with self.assertRaisesRegex(rac.ContentError, "platform"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_negative_control_unreadable_provenance_fires(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _cli, sdk = make_platform(root, "linux-x64")
            write_archive(
                root / rac.sdk_asset_name("linux-x64"),
                sdk,
                as_zip=False,
                mode_overrides={"pulp-sdk/sdk-provenance.json": 0o600},
            )
            with self.assertRaisesRegex(rac.ContentError, "not world-readable"):
                rac.verify_platform(
                    root, "linux-x64", VERSION, SOURCE_SHA, native_signatures=False
                )

    def test_pre_contract_release_is_explicitly_skipped(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            self.assertEqual(
                rac.main(
                    [
                        td,
                        "--platform",
                        "linux-x64",
                        "--version",
                        "0.759.0",
                        "--source-sha",
                        SOURCE_SHA,
                    ]
                ),
                0,
            )

    def test_historical_matrix_without_provenance_floor_remains_loadable(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "historical-matrix.json"
            document = json.loads(rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
            del document["sdk_provenance_floor"]
            del document["capability_handoff_floor"]
            del document["gpu_health_contract_floor"]
            del document["gpu_health_v2_contract_floor"]
            del document["gpu_health_run_attestation_contract_floor"]
            del document[
                "gpu_health_run_attestation_verification_contract_floor"
            ]
            del document["gpu_probe_contract_floor"]
            del document["gpu_recipe_catalog_floor"]
            del document["gpu_recipe_catalog_sha256"]
            del document["threejs_runtime_floor"]
            del document["gpu_health_read_contract_floor"]
            del document["gpu_dpr_experiment_contract_floor"]
            del document["gpu_dpr_experiment_v2_contract_floor"]
            del document["gpu_trace_human_review_contract_floor"]
            del document["inspector_sdk_floor"]
            del document["control_broker_floor"]
            del document["control_standalone_host_floor"]
            del document["materialized_binding_contract_floor"]
            path.write_text(json.dumps(document), encoding="utf-8")
            historical = rac.ProductMatrix.load(path)
            self.assertEqual(historical.sdk_provenance_floor, "999999.0.0")
            self.assertEqual(historical.capability_handoff_floor, "999999.0.0")
            self.assertEqual(historical.gpu_health_contract_floor, "999999.0.0")
            self.assertEqual(historical.gpu_health_v2_contract_floor, "999999.0.0")
            self.assertEqual(
                historical.gpu_health_run_attestation_contract_floor,
                "999999.0.0",
            )
            self.assertEqual(
                historical.gpu_health_run_attestation_verification_contract_floor,
                "999999.0.0",
            )
            self.assertEqual(historical.gpu_probe_contract_floor, "999999.0.0")
            self.assertEqual(historical.gpu_recipe_catalog_floor, "999999.0.0")
            self.assertEqual(historical.gpu_recipe_catalog_sha256, {})
            self.assertEqual(historical.threejs_runtime_floor, "999999.0.0")
            self.assertEqual(
                historical.gpu_health_read_contract_floor, "999999.0.0"
            )
            self.assertEqual(
                historical.gpu_dpr_experiment_contract_floor, "999999.0.0"
            )
            self.assertEqual(
                historical.gpu_dpr_experiment_v2_contract_floor, "999999.0.0"
            )
            self.assertEqual(
                historical.gpu_trace_human_review_contract_floor, "999999.0.0"
            )
            self.assertEqual(historical.inspector_sdk_floor, "999999.0.0")
            self.assertEqual(historical.control_broker_floor, "999999.0.0")
            self.assertEqual(
                historical.control_standalone_host_floor, "999999.0.0"
            )
            self.assertEqual(
                historical.materialized_binding_contract_floor, "999999.0.0"
            )
            self.assertNotIn(
                "pulp-control-broker",
                rac.cli_members("darwin-arm64", historical, "0.795.0"),
            )
            self.assertNotIn(
                "pulp-sdk/sdk-provenance.json",
                rac.required_sdk_members("linux-x64", historical, "0.763.0"),
            )


def cmake_standalone_capability_declaration() -> tuple[list[str], list[str], list[str]]:
    """Read the host's capability sets out of CMakeLists.txt.

    CMake decides what the standalone host declares and this module decides what
    a release artifact may contain. Nothing compared the two, so the Python list
    could fall behind the build and the disagreement surfaced only at artifact
    verification, after a full release build, as an opaque tuple diff.

    Every step below raises rather than returning an empty set: if the CMake
    block is renamed or restructured, the drift test must fail loudly instead of
    silently comparing nothing and passing.
    """

    text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    seed = re.search(
        r"set\(_pulp_control_standalone_capabilities\s*\"([^\"]*)\"\s*\)",
        text,
    )
    if seed is None:
        raise AssertionError(
            "CMakeLists.txt no longer seeds _pulp_control_standalone_capabilities "
            "in a form this test can read; update the parser with the CMake change"
        )
    base = [entry for entry in seed.group(1).split(";") if entry]
    # The optional set is declared only when the host's control runtime holds
    # the full Standalone composition, which needs the GPU (inspect/CMakeLists.txt).
    # The contract composition (the UI from Vellum) declares its own set.
    guarded = re.search(
        r"if\(_pulp_control_standalone_composition STREQUAL \"full\"\)\s*"
        r"list\(APPEND _pulp_control_standalone_capabilities\s*\"([^\"]*)\"\s*\)\s*"
        r"elseif\(_pulp_control_standalone_composition STREQUAL \"contract\"\)\s*"
        r"(?:#[^\n]*\n\s*)*"
        r"list\(APPEND _pulp_control_standalone_capabilities\s*((?:\"[^\"]*\"\s*)+)\)\s*"
        r"endif\(\)",
        text,
    )
    if guarded is None:
        raise AssertionError(
            "CMakeLists.txt no longer guards a capability behind the full and contract "
            "Standalone compositions in a form this test can read; update the parser "
            "with the CMake change"
        )
    optional = [entry for entry in guarded.group(1).split(";") if entry]
    contract = re.findall(r"\"([^\"]+)\"", guarded.group(2))
    if not base or not optional or not contract:
        raise AssertionError(
            f"parsed an empty capability set from CMakeLists.txt: "
            f"base={base}, optional={optional}, contract={contract}"
        )
    return base, optional, contract


# The production matrix carries the Vellum-mode data (the CLI record floor and
# the UI archives such an SDK drops) separately from the rule that reads it.
# The rule's tests use this fixture so they hold with or without that data.
_KNOWN_STEMS = set(rac.DEFAULT_MATRIX.pulp_library_stems).union(
    *rac.DEFAULT_MATRIX.platform_library_stems.values()
)
RULE_MATRIX = replace(
    rac.DEFAULT_MATRIX,
    cli_ui_mode_floor=VERSION,
    ui_from_vellum_absent_library_stems=frozenset(
        stem
        for stem in _KNOWN_STEMS
        if stem.startswith(("pulp-view", "pulp-standalone"))
        or stem in {"pulp-bundled-fonts", "pulp-canvas", "pulp-render",
                    "pulp-design-import", "pulp-design-import-audio-pack"}
    ),
)


def standalone_capability_archive(
    root: Path, capabilities: list[str], ui_from_vellum: bool = False
) -> Path:
    """A darwin CLI archive whose standalone host declares exactly these.

    It records `ui_from_vellum` as the mode of the build that made it.
    """

    path = root / rac.cli_asset_name("darwin-arm64")
    write_archive(
        path,
        set(rac.cli_members("darwin-arm64", RULE_MATRIX, VERSION)),
        as_zip=False,
        platform="darwin-arm64",
        payload_overrides={
            rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST: standalone_manifest_payload(
                capabilities
            ),
            rac.CONTROL_STANDALONE_HOST_CLI_MEMBER: standalone_host_payload(
                capabilities
            ),
            rac.CLI_UI_MODE_MEMBER: cli_ui_mode_payload(ui_from_vellum),
        },
    )
    return path


def _tiny_zip() -> bytes:
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w") as archive:
        archive.writestr("x", b"x")
    return buffer.getvalue()


def add_tar_entry(path: Path, info: tarfile.TarInfo) -> None:
    """Rewrite the gzip tarball at `path` with one more entry appended."""
    with tarfile.open(path, "r:gz") as source:
        entries = [(member, source.extractfile(member).read() if member.isfile() else None)
                   for member in source.getmembers()]
    with tarfile.open(path, "w:gz") as target:
        for member, data in entries:
            target.addfile(member, io.BytesIO(data) if data is not None else None)
        target.addfile(info)


class ArchiveEntriesAndFormat(unittest.TestCase):
    """A release archive holds regular files and directories, in its platform's
    format, read from the bytes rather than the name."""

    PLATFORM = "darwin-arm64"

    def verify(self, root: Path, platform: str | None = None) -> None:
        rac.verify_platform(
            root, platform or self.PLATFORM, VERSION, SOURCE_SHA, native_signatures=False
        )

    def test_a_valid_darwin_release_verifies(self) -> None:
        # Control for the refusals below: the same archives, unaltered, pass.
        with tempfile.TemporaryDirectory() as td:
            make_platform(Path(td), self.PLATFORM)
            self.verify(Path(td))

    def test_an_unexpected_symlink_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, self.PLATFORM)
            link = tarfile.TarInfo("pulp/extra-link")
            link.type = tarfile.SYMTYPE
            link.linkname = "pulp"
            add_tar_entry(root / rac.cli_asset_name(self.PLATFORM), link)
            with self.assertRaisesRegex(rac.ContentError, "unsupported archive entry.*symlink"):
                self.verify(root)

    def test_an_unexpected_hard_link_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, self.PLATFORM)
            link = tarfile.TarInfo("pulp/extra-hard-link")
            link.type = tarfile.LNKTYPE
            link.linkname = sorted(cli)[0]
            add_tar_entry(root / rac.cli_asset_name(self.PLATFORM), link)
            with self.assertRaisesRegex(rac.ContentError, "unsupported archive entry.*hard link"):
                self.verify(root)

    def test_a_directory_named_like_a_file_member_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, self.PLATFORM)
            shadow = tarfile.TarInfo(sorted(cli)[0])
            shadow.type = tarfile.DIRTYPE
            add_tar_entry(root / rac.cli_asset_name(self.PLATFORM), shadow)
            with self.assertRaisesRegex(rac.ContentError, "duplicate archive member"):
                self.verify(root)

    def test_zip_data_under_a_darwin_name_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, self.PLATFORM)
            write_archive(root / rac.cli_asset_name(self.PLATFORM), cli, as_zip=True,
                          platform=self.PLATFORM)
            with self.assertRaisesRegex(rac.ContentError, "must be gzip tar data"):
                self.verify(root)

    def test_zip_data_behind_a_gzip_header_is_refused(self) -> None:
        # One file, two readings: it starts with the gzip magic, so the format
        # check takes it for a tarball, while its ZIP central directory makes
        # it a readable ZIP. The reader must use the format the check decided,
        # never re-detect it, or the Unix mode checks are skipped.
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, self.PLATFORM)
            path = root / rac.cli_asset_name(self.PLATFORM)
            write_archive(path, cli, as_zip=True, platform=self.PLATFORM)
            path.write_bytes(b"\x1f\x8b" + bytes(14) + path.read_bytes())
            self.assertTrue(zipfile.is_zipfile(path))
            with self.assertRaisesRegex(
                    rac.ContentError, "not a valid gzip stream|also readable as a zip|data follows"):
                self.verify(root)

    def test_valid_gzip_release_also_readable_as_zip_is_refused(self) -> None:
        for sdk in (False, True):
            with self.subTest(sdk=sdk), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                _, members = make_platform(root, self.PLATFORM)
                self.verify(root)
                asset = rac.sdk_asset_name if sdk else rac.cli_asset_name
                path = root / asset(self.PLATFORM)
                if sdk:
                    # ZIP readers only search the last 64 KiB for the end record.
                    # The polyglot must reach format detection before SDK member checks.
                    write_archive(path, members - FIXTURE_NOTICES.keys(), as_zip=False,
                                  platform=self.PLATFORM)
                original = gzip.decompress(path.read_bytes())
                buffer = io.BytesIO()
                with zipfile.ZipFile(buffer, "w") as archive:
                    archive.writestr("other", b"alternate payload")
                    archive.writestr("second", b"another payload")
                payload = buffer.getvalue()
                # Embed a complete ZIP in FEXTRA, inside the single gzip
                # stream rather than appending bytes after its trailer.
                extra = b"ZI" + len(payload).to_bytes(2, "little") + payload
                raw = gzip.compress(original)
                path.write_bytes(raw[:3] + bytes([raw[3] | 4]) + raw[4:10]
                                 + len(extra).to_bytes(2, "little") + extra + raw[10:])
                self.assertEqual(gzip.decompress(path.read_bytes()), original)
                with zipfile.ZipFile(path) as archive:
                    self.assertEqual(archive.read("other"), b"alternate payload")
                with self.assertRaisesRegex(rac.ContentError, "also readable as a zip"):
                    self.verify(root)
                for limit, value, message in (
                    ("MAX_ARCHIVE_METADATA_BYTES", 16, "central metadata exceeds"),
                    ("MAX_ARCHIVE_ENTRIES", 1, "entries exceeds"),
                ):
                    with self.subTest(limit=limit), mock.patch.object(rac, limit, value), mock.patch.object(
                        rac.zipfile, "ZipFile",
                        side_effect=AssertionError("ZIP inventory allocated before polyglot bounds"),
                    ):
                        with self.assertRaisesRegex(rac.ContentError, message):
                            rac.require_archive_format(path, self.PLATFORM, sdk=sdk)
                # ZipFile ignores the declared count: bound actual records too.
                raw = bytearray(path.read_bytes())
                end = raw.rfind(b"PK\x05\x06")
                raw[end + 8:end + 12] = b"\x01\x00" * 2
                path.write_bytes(raw)
                with mock.patch.object(rac, "MAX_ARCHIVE_ENTRIES", 1), mock.patch.object(
                    rac.zipfile, "ZipFile",
                    side_effect=AssertionError("ZIP inventory allocated before actual count bound"),
                ):
                    with self.assertRaisesRegex(rac.ContentError, "entries exceeds"):
                        rac.require_archive_format(path, self.PLATFORM, sdk=sdk)

    def test_valid_gzip_release_with_incidental_zip_eocd_verifies(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, self.PLATFORM)
            for asset in (rac.cli_asset_name(self.PLATFORM), rac.sdk_asset_name(self.PLATFORM)):
                path = root / asset
                original = path.read_bytes()
                payload = b"PK\x05\x06" + b"\xff" * 18
                # A valid gzip extra subfield can contain arbitrary bytes.
                # Keep the release payload unchanged while fooling ZIP's probe.
                extra = b"ZI" + len(payload).to_bytes(2, "little") + payload
                raw = gzip.compress(gzip.decompress(original))
                path.write_bytes(raw[:3] + bytes([raw[3] | 4]) + raw[4:10]
                                 + len(extra).to_bytes(2, "little") + extra + raw[10:])
                self.assertEqual(gzip.decompress(path.read_bytes()), gzip.decompress(original))
                # Whether the ZIP probe accepts the EOCD-shaped bytes inside
                # the gzip metadata depends on the Python version. Older
                # releases accept them and then refuse to open the file; newer
                # ones do not classify it as ZIP at all. Either way it is not
                # an archive we would read as ZIP.
                if zipfile.is_zipfile(path):
                    with self.assertRaises(zipfile.BadZipFile):
                        with zipfile.ZipFile(path):
                            pass
            self.verify(root)

    def test_a_sticky_standalone_manifest_is_refused(self) -> None:
        # The reader keeps the full mode, so the special bit is seen.
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, self.PLATFORM)
            write_archive(
                root / rac.cli_asset_name(self.PLATFORM), cli, as_zip=False,
                platform=self.PLATFORM,
                mode_overrides={rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST: 0o1600},
            )
            with self.assertRaisesRegex(rac.ContentError, "setuid, setgid or sticky"):
                self.verify(root)

    def test_a_setgid_shipped_binary_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, self.PLATFORM)
            binary = sorted(rac.cli_binary_members(self.PLATFORM, rac.DEFAULT_MATRIX, VERSION))[0]
            write_archive(
                root / rac.cli_asset_name(self.PLATFORM), cli, as_zip=False,
                platform=self.PLATFORM, mode_overrides={binary: 0o2755},
            )
            with self.assertRaisesRegex(rac.ContentError, "setuid, setgid or sticky"):
                self.verify(root)

    def test_windows_zip_archives_still_verify(self) -> None:
        # The Windows CLI is a ZIP, and the Windows SDK keeps its .tar.gz name
        # over ZIP data.
        for platform in ("windows-x64", "windows-arm64"):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                make_platform(root, platform)
                with (root / rac.sdk_asset_name(platform)).open("rb") as handle:
                    self.assertEqual(handle.read(2), b"PK")
                self.verify(root, platform)


class ArchiveEntryValidationMatrix(unittest.TestCase):
    """Every malformed entry is refused, in every archive format a platform
    ships, before any inventory check; the unaltered archives still verify."""

    # (platform, which archive, format): every format each platform ships.
    LAYOUTS = (
        ("darwin-arm64", "cli", "tar"),
        ("darwin-arm64", "sdk", "tar"),
        ("linux-x64", "cli", "tar"),
        ("linux-x64", "sdk", "tar"),
        ("windows-x64", "cli", "zip"),
        ("windows-x64", "sdk", "zip"),
        ("windows-x64", "sdk", "tar"),
    )

    @staticmethod
    def _tar_entry(name: str, kind: str, linkname: str = "") -> tarfile.TarInfo:
        info = tarfile.TarInfo(name)
        info.type = {
            "symlink": tarfile.SYMTYPE, "hardlink": tarfile.LNKTYPE,
            "fifo": tarfile.FIFOTYPE, "char": tarfile.CHRTYPE, "block": tarfile.BLKTYPE,
            "dir": tarfile.DIRTYPE, "file": tarfile.REGTYPE, "contiguous": tarfile.CONTTYPE,
        }[kind]
        info.linkname = linkname
        info.mode = 0o755 if kind == "dir" else 0o644
        return info

    @staticmethod
    def _zip_entry(name: str, unix: int, dos: int = 0) -> zipfile.ZipInfo:
        info = zipfile.ZipInfo(name)
        info.external_attr = (unix << 16) | dos
        return info

    def _cases(self, fmt: str, member: str) -> list[tuple[str, object, str]]:
        """(label, entry to add, expected refusal) for one archive format."""
        unsupported, unsafe = "unsupported archive entry", "unsafe archive member path"
        if fmt == "tar":
            entry = self._tar_entry
            return [
                ("symlink", entry("pulp-extra", "symlink", member), unsupported),
                ("hard link", entry("pulp-extra", "hardlink", member), unsupported),
                ("fifo", entry("pulp-extra", "fifo"), unsupported),
                ("char device", entry("pulp-extra", "char"), unsupported),
                ("block device", entry("pulp-extra", "block"), unsupported),
                ("directory-named link", entry("pulp-extra/", "symlink", member), unsupported),
                ("drive letter", entry("C:/pulp-extra", "file"), unsafe),
                ("backslash", entry("pulp\\extra", "file"), unsafe),
                ("parent segment", entry("../pulp-extra", "file"), unsafe),
                ("absolute", entry("/pulp-extra", "file"), unsafe),
                ("dot segment", entry("./pulp-extra", "file"), unsafe),
                ("duplicate file", entry(member, "file"), "duplicate archive member"),
                ("directory shadowing a file", entry(member, "dir"), "duplicate archive member"),
                ("entry under a file", entry(member + "/child", "file"), "lies under the file"),
                ("case variant", entry(member.upper(), "file"), "duplicate archive member"),
                ("trailing dot", entry(member + ".", "file"), "duplicate archive member"),
                ("NFC and NFD", [entry("pulp-caf\u00e9", "file"), entry("pulp-cafe\u0301", "file")],
                 "duplicate archive member"),
                ("control character", entry("pulp\x01extra", "file"), unsafe),
                ("contiguous entry", entry("pulp-extra", "contiguous"), unsupported),
            ]
        entry = self._zip_entry
        return [
            ("symlink", entry("pulp-extra", 0o120777), unsupported),
            ("fifo", entry("pulp-extra", 0o010644), unsupported),
            ("char device", entry("pulp-extra", 0o020644), unsupported),
            ("block device", entry("pulp-extra", 0o060644), unsupported),
            ("directory-named link", entry("pulp-extra/", 0o120777), unsupported),
            ("file with a DOS directory attribute", entry("pulp-extra", 0o100644, 0x10), unsupported),
            ("drive letter", entry("C:/pulp-extra", 0o100644), unsafe),
            ("backslash", (entry("pulp_extra", 0o100644), b"pulp\\extra"), unsafe),
            ("parent segment", entry("../pulp-extra", 0o100644), unsafe),
            ("absolute", entry("/pulp-extra", 0o100644), unsafe),
            ("dot segment", entry("./pulp-extra", 0o100644), unsafe),
            ("duplicate directory", [entry("pulp-extra/", 0o040755), entry("pulp-extra/", 0o040755)],
             "duplicate archive member"),
            ("directory shadowing a file", entry(member + "/", 0o040755), "duplicate archive member"),
            ("entry under a file", entry(member + "/child", 0o100644), "lies under the file"),
            ("case variant", entry(member.upper(), 0o100644), "duplicate archive member"),
            ("trailing dot", entry(member + ".", 0o100644), "duplicate archive member"),
            ("NFC and NFD", [entry("pulp-caf\u00e9", 0o100644), entry("pulp-cafe\u0301", 0o100644)],
             "duplicate archive member"),
            ("control character", entry("pulp\x01extra", 0o100644), unsafe),
        ]

    def _write(self, root: Path, platform: str, which: str, fmt: str) -> tuple[Path, set[str]]:
        cli, sdk = make_platform(root, platform)
        members = cli if which == "cli" else sdk
        path = root / (rac.cli_asset_name(platform) if which == "cli" else rac.sdk_asset_name(platform))
        write_archive(path, members, as_zip=(fmt == "zip"), platform=platform)
        return path, members

    def _verify(self, path: Path, platform: str, which: str) -> None:
        if which == "cli":
            rac.verify_cli_archive(path, platform, VERSION)
        else:
            rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA)

    def _append_zip_entry(self, path: Path, entry) -> None:
        # ZipInfo rewrites host separators on Windows. Keep the malformed
        # bytes out of its constructor and patch both stored records instead.
        info, stored_name = entry if isinstance(entry, tuple) else (entry, None)
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")  # ZipFile warns on a duplicate name
            with zipfile.ZipFile(path, "a") as archive:
                archive.writestr(info, b"")
        if stored_name is not None:
            raw_name = info.filename.encode()
            data = path.read_bytes()
            self.assertEqual(len(raw_name), len(stored_name))
            self.assertEqual(data.count(raw_name), 2)
            path.write_bytes(data.replace(raw_name, stored_name))

    def test_malformed_zip_fixture_preserves_backslashes_on_windows(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path, _members = self._write(Path(td), "windows-x64", "cli", "zip")
            # Exercise ZipInfo's Windows constructor behavior on every host.
            with mock.patch.object(zipfile.os, "sep", "\\"):
                entry = next(item for label, item, _ in self._cases("zip", "LICENSE")
                             if label == "backslash")
                self._append_zip_entry(path, entry)
            self.assertEqual(path.read_bytes().count(b"pulp\\extra"), 2)
            with self.assertRaisesRegex(rac.ContentError, "unsafe archive member path"):
                self._verify(path, "windows-x64", "cli")

    def test_unaltered_archives_verify(self) -> None:
        for platform, which, fmt in self.LAYOUTS:
            with self.subTest(platform=platform, archive=which, fmt=fmt), \
                    tempfile.TemporaryDirectory() as td:
                path, _members = self._write(Path(td), platform, which, fmt)
                self._verify(path, platform, which)

    def test_every_malformed_entry_is_refused(self) -> None:
        for platform, which, fmt in self.LAYOUTS:
            for label, entry, expected in self._cases(fmt, "LICENSE"):
                with self.subTest(platform=platform, archive=which, fmt=fmt, case=label), \
                        tempfile.TemporaryDirectory() as td:
                    path, members = self._write(Path(td), platform, which, fmt)
                    member = sorted(members)[0]
                    entry = next(e for lbl, e, _x in self._cases(fmt, member) if lbl == label)
                    for item in entry if isinstance(entry, list) else [entry]:
                        if fmt == "tar":
                            add_tar_entry(path, item)
                        else:
                            self._append_zip_entry(path, item)
                    with self.assertRaisesRegex(rac.ContentError, expected):
                        self._verify(path, platform, which)

    def test_a_repeated_directory_is_refused_in_a_tarball(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path, _members = self._write(Path(td), "linux-x64", "sdk", "tar")
            add_tar_entry(path, self._tar_entry("pulp-sdk-extra", "dir"))
            add_tar_entry(path, self._tar_entry("pulp-sdk-extra", "dir"))
            with self.assertRaisesRegex(rac.ContentError, "duplicate archive member"):
                self._verify(path, "linux-x64", "sdk")

    def test_a_file_above_a_directory_is_refused_in_either_order(self) -> None:
        for order in ("file first", "directory first"):
            with self.subTest(order=order), tempfile.TemporaryDirectory() as td:
                path, _members = self._write(Path(td), "linux-x64", "sdk", "tar")
                entries = [self._tar_entry("pulp-sdk-extra", "file"),
                           self._tar_entry("pulp-sdk-extra/below", "dir")]
                for entry in entries if order == "file first" else reversed(entries):
                    add_tar_entry(path, entry)
                with self.assertRaisesRegex(rac.ContentError, "lies under the file"):
                    self._verify(path, "linux-x64", "sdk")

    def test_a_backslash_path_is_not_credited_as_a_nested_member(self) -> None:
        # A tarball storing "pulp-sdk\\LICENSE.md" must not stand in for
        # "pulp-sdk/LICENSE.md": nothing rewrites a stored path.
        with tempfile.TemporaryDirectory() as td:
            path, members = self._write(Path(td), "linux-x64", "sdk", "tar")
            nested = next(m for m in sorted(members) if "/" in m)
            with tarfile.open(path, "r:gz") as source:
                kept = [(m, source.extractfile(m).read() if m.isfile() else None)
                        for m in source.getmembers()]
            with tarfile.open(path, "w:gz") as target:
                for info, data in kept:
                    if info.name == nested:
                        info.name = nested.replace("/", "\\")
                    target.addfile(info, io.BytesIO(data) if data is not None else None)
            with self.assertRaisesRegex(rac.ContentError, "unsafe archive member path"):
                self._verify(path, "linux-x64", "sdk")

    def _zip_with(self, root: Path, platform: str, which: str, patch) -> Path:
        path, _members = self._write(root, platform, which, "zip")
        patch(path)
        return path

    def test_zip_encryption_and_unknown_compression_are_refused(self) -> None:
        def encrypted(path: Path) -> None:
            data = bytearray(path.read_bytes())
            # Set the encryption flag in the first local header and its
            # central directory record (general-purpose flag bit 0).
            local = data.find(b"PK\x03\x04")
            data[local + 6] |= 0x1
            central = data.find(b"PK\x01\x02")
            data[central + 8] |= 0x1
            path.write_bytes(bytes(data))

        def bzip2(path: Path) -> None:
            with zipfile.ZipFile(path, "a", compression=zipfile.ZIP_BZIP2) as archive:
                archive.writestr("pulp-extra", b"x")

        for patch, expected in ((encrypted, "encrypted zip entry"), (bzip2, "compression method 12")):
            with self.subTest(case=expected), tempfile.TemporaryDirectory() as td:
                path = self._zip_with(Path(td), "windows-x64", "cli", patch)
                with self.assertRaisesRegex(rac.ContentError, expected):
                    self._verify(path, "windows-x64", "cli")

    def test_a_zip_local_header_naming_another_file_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path, members = self._write(Path(td), "windows-x64", "cli", "zip")
            first = sorted(members)[0].encode()
            data = bytearray(path.read_bytes())
            local = data.find(b"PK\x03\x04")
            start = local + 30
            assert data[start:start + len(first)] == first
            data[start] = ord("Q") if data[start] != ord("Q") else ord("R")
            path.write_bytes(bytes(data))
            with self.assertRaisesRegex(rac.ContentError, "not readable as listed"):
                self._verify(path, "windows-x64", "cli")

    def test_gzip_streams_must_be_one_complete_member(self) -> None:
        cases = {
            "trailing bytes": lambda raw: raw + b"trailing",
            "a second gzip member": lambda raw: raw + gzip.compress(b"x" * 512),
            "an appended zip": lambda raw: raw + _tiny_zip(),
            "truncated": lambda raw: raw[:-10],
        }
        for label, mutate in cases.items():
            with self.subTest(case=label), tempfile.TemporaryDirectory() as td:
                path, _members = self._write(Path(td), "linux-x64", "cli", "tar")
                path.write_bytes(mutate(path.read_bytes()))
                with self.assertRaisesRegex(
                        rac.ContentError, "data follows|also readable as a zip|truncated|not a valid gzip"):
                    self._verify(path, "linux-x64", "cli")

    def test_unix_members_may_not_be_group_or_world_writable(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, "linux-x64")
            member = sorted(cli)[0]
            path = root / rac.cli_asset_name("linux-x64")
            write_archive(path, cli, as_zip=False, platform="linux-x64",
                          mode_overrides={member: 0o666})
            with self.assertRaisesRegex(rac.ContentError, "group- or world-writable"):
                self._verify(path, "linux-x64", "cli")

    def test_a_windows_sdk_tarball_with_0777_modes_verifies(self) -> None:
        # What real Windows SDK tarballs record for every entry.
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _cli, sdk = make_platform(root, "windows-x64")
            path = root / rac.sdk_asset_name("windows-x64")
            write_archive(path, sdk, as_zip=False, platform="windows-x64",
                          mode_overrides={name: 0o777 for name in sdk})
            self._verify(path, "windows-x64", "sdk")

    def test_a_case_variant_of_a_forbidden_sdk_member_is_found(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path, _members = self._write(Path(td), "linux-x64", "sdk", "tar")
            info = self._tar_entry(rac.VELLUM_D15_DEVELOPMENT_RUNTIME_MEMBER.upper().replace(
                "PULP-SDK/", "pulp-sdk/"), "file")
            add_tar_entry(path, info)
            with self.assertRaisesRegex(rac.ContentError, "development-only Vellum D15 runtime"):
                self._verify(path, "linux-x64", "sdk")

    def test_entry_count_and_size_limits(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path, members = self._write(Path(td), "linux-x64", "cli", "tar")
            with mock.patch.object(rac, "MAX_ARCHIVE_ENTRIES", len(members) - 1):
                with self.assertRaisesRegex(rac.ContentError, "entries exceeds"):
                    self._verify(path, "linux-x64", "cli")
            with mock.patch.object(rac, "MAX_ARCHIVE_TOTAL_BYTES", 1):
                with self.assertRaisesRegex(rac.ContentError, "total uncompressed size"):
                    self._verify(path, "linux-x64", "cli")

    def test_directory_modes_are_checked(self) -> None:
        for mode, expected in ((0o1755, "setuid, setgid or sticky"), (0o777, "group- or world-writable")):
            with self.subTest(mode=oct(mode)), tempfile.TemporaryDirectory() as td:
                path, _members = self._write(Path(td), "linux-x64", "sdk", "tar")
                info = self._tar_entry("pulp-sdk-extra-dir", "dir")
                info.mode = mode
                add_tar_entry(path, info)
                with self.assertRaisesRegex(rac.ContentError, expected):
                    self._verify(path, "linux-x64", "sdk")

    def test_an_unlisted_zip_local_record_is_refused(self) -> None:
        # A local record placed before the central directory, which the
        # central directory does not list: another ZIP reader could still find it.
        with tempfile.TemporaryDirectory() as td:
            path, _members = self._write(Path(td), "windows-x64", "cli", "zip")
            data = bytearray(path.read_bytes())
            with zipfile.ZipFile(path) as archive:
                start = archive.start_dir
            hidden = _tiny_zip()
            hidden = hidden[: hidden.find(b"PK\x01\x02")]
            data[start:start] = hidden
            eocd = data.rfind(b"PK\x05\x06")
            offset = int.from_bytes(data[eocd + 16:eocd + 20], "little") + len(hidden)
            data[eocd + 16:eocd + 20] = offset.to_bytes(4, "little")
            path.write_bytes(bytes(data))
            with self.assertRaisesRegex(rac.ContentError, "unlisted data"):
                self._verify(path, "windows-x64", "cli")

    def test_forbidden_member_targets_are_folded_too(self) -> None:
        # A comparison target spelled with uppercase still matches a stored
        # lowercase path: both sides are folded.
        names = {"pulp-sdk/bin/browser_capture-v1/runtime.js"}
        with mock.patch.object(rac, "SDK_IMPORTER_RUNTIME_PREFIXES",
                               ("pulp-sdk/bin/Browser_Capture-v1/",)):
            _ui, importer = rac.ui_from_vellum_forbidden_members(
                names, "linux-x64", rac.DEFAULT_MATRIX)
        self.assertEqual(importer, ["pulp-sdk/bin/browser_capture-v1/runtime.js"])

    def test_library_inventory_folds_the_matrix_stems_too(self) -> None:
        # A stem the matrix spells in mixed case still matches the archive's
        # library: the observed paths are folded, so the stems must be too.
        folded = {rac.fold_member_path("pulp-sdk/lib/libpulp-format.a")}
        self.assertEqual(
            rac.library_inventory_mismatch(folded, "linux-x64", {"pulp-Format"}), ([], [])
        )
        # Control: a genuinely different stem is still missing, and the
        # archive's library stale.
        self.assertEqual(
            rac.library_inventory_mismatch(folded, "linux-x64", {"pulp-other"}),
            (["pulp-other"], ["pulp-format"]),
        )

    def test_signature_check_uses_the_decided_format(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cli, _sdk = make_platform(root, "darwin-arm64")
            write_archive(root / rac.cli_asset_name("darwin-arm64"), cli, as_zip=True,
                          platform="darwin-arm64")
            # Pretend to be the macOS host the check requires, and refuse any
            # codesign call: the format must be rejected before a signature runs.
            with mock.patch.object(rac.sys, "platform", "darwin"), mock.patch.object(
                rac.subprocess, "run", side_effect=AssertionError("codesign ran")
            ):
                with self.assertRaisesRegex(rac.ContentError, "must be gzip tar data"):
                    rac.verify_native_macos_signatures(root, "darwin-arm64", VERSION)

    def test_combined_signature_verification_reuses_validated_archives(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "darwin-arm64")
            with mock.patch.object(rac.sys, "platform", "darwin"), mock.patch.object(
                rac, "_require_single_gzip_member", wraps=rac._require_single_gzip_member
            ) as precheck, mock.patch.object(
                rac, "_require_tar_framing", wraps=getattr(rac, "_require_tar_framing", lambda *_args: None), create=True
            ) as framing, mock.patch.object(
                rac.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "", "")
            ) as codesign:
                rac.verify_platform(root, "darwin-arm64", VERSION, SOURCE_SHA, native_signatures=True)
                self.assertEqual(precheck.call_count, 2)
                self.assertEqual(framing.call_count, 2)
                self.assertGreater(codesign.call_count, 0)
                precheck.reset_mock()
                framing.reset_mock()
                rac.verify_native_macos_signatures(root, "darwin-arm64", VERSION)
                self.assertEqual(precheck.call_count, 2)
                self.assertEqual(framing.call_count, 2)

    def test_native_signatures_cover_bundled_node_in_both_archives(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_platform(root, "darwin-arm64")
            for needle in ("browser_capture/node", "browser_capture-v1/node"):
                checked = []

                def run(args, **_kwargs):
                    checked.append(args[-1])
                    failing = args[-1].endswith("/" + needle)
                    return subprocess.CompletedProcess(args, 1 if failing else 0, "", "node unsigned")

                with self.subTest(needle=needle), mock.patch.object(
                    rac.sys, "platform", "darwin"
                ), mock.patch.object(rac.subprocess, "run", side_effect=run):
                    with self.assertRaisesRegex(rac.ContentError, "invalid or missing code signature"):
                        rac.verify_native_macos_signatures(root, "darwin-arm64", VERSION)
                    self.assertTrue(any(c.endswith("/" + needle) for c in checked))

    def test_sdk_importer_must_be_executable_only_when_it_ships(self) -> None:
        importer = "pulp-sdk/bin/pulp-import-design"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _cli, sdk = make_platform(root, "linux-x64")
            self.assertIn(importer, sdk)
            path = root / rac.sdk_asset_name("linux-x64")
            write_archive(path, sdk, as_zip=False, platform="linux-x64",
                          mode_overrides={importer: 0o644})
            with self.assertRaisesRegex(rac.ContentError, "non-executable"):
                self._verify(path, "linux-x64", "sdk")
            # A Vellum-UI SDK ships no importer, so the requirement is absent.
            vellum = set(rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, VERSION, True))
            self.assertNotIn(importer, vellum)

    def test_bundled_node_runtimes_take_the_executable_checks(self) -> None:
        for which, member in (("cli", "browser_capture/node"),
                              ("sdk", "pulp-sdk/bin/browser_capture-v1/node")):
            for mode, expected in ((0o644, "non-executable"), (0o4755, "setuid, setgid or sticky")):
                with self.subTest(archive=which, mode=oct(mode)), tempfile.TemporaryDirectory() as td:
                    root = Path(td)
                    cli, sdk = make_platform(root, "linux-x64")
                    members = cli if which == "cli" else sdk
                    self.assertIn(member, members)
                    path = root / (rac.cli_asset_name("linux-x64") if which == "cli"
                                   else rac.sdk_asset_name("linux-x64"))
                    write_archive(path, members, as_zip=False, platform="linux-x64",
                                  mode_overrides={member: mode})
                    with self.assertRaisesRegex(rac.ContentError, expected):
                        self._verify(path, "linux-x64", which)


    def test_windows_component_rules_cover_every_windows_archive(self) -> None:
        bad_components = ("CON", "con.txt", "AUX .log", "LPT9.bin", "COM¹", "NUL ", "COM0", "LPT0") + tuple(
            f"bad{char}name" for char in '<>"|?*'
        )
        for platform, which, fmt in self.LAYOUTS:
            if not platform.startswith("windows-"):
                continue
            for component in bad_components:
                with self.subTest(archive=which, fmt=fmt, component=component), tempfile.TemporaryDirectory() as td:
                    path, _members = self._write(Path(td), platform, which, fmt)
                    # Unused directories are legal inventory-wise, so a matrix
                    # mismatch cannot mask the Windows-name check.
                    name = f"extra/{component}/"
                    if fmt == "tar":
                        add_tar_entry(path, self._tar_entry(name, "dir"))
                    else:
                        with zipfile.ZipFile(path, "a") as archive:
                            archive.writestr(self._zip_entry(name, 0o040755), b"")
                    with self.assertRaisesRegex(rac.ContentError, "unsafe Windows archive member path"):
                        self._verify(path, platform, which)

    def test_zip_special_mode_bits_are_rejected_for_files_and_directories(self) -> None:
        for which in ("cli", "sdk"):
            for kind in ("file", "dir"):
                for special in (0o4000, 0o2000, 0o1000):
                    with self.subTest(archive=which, kind=kind, special=oct(special)), tempfile.TemporaryDirectory() as td:
                        path, members = self._write(Path(td), "windows-x64", which, "zip")
                        if kind == "file":
                            write_archive(path, members, as_zip=True, platform="windows-x64",
                                          mode_overrides={sorted(members)[0]: 0o755 | special})
                        else:
                            with zipfile.ZipFile(path, "a") as archive:
                                archive.writestr(self._zip_entry("extra/", 0o040755 | special), b"")
                        with self.assertRaisesRegex(rac.ContentError, "setuid, setgid or sticky"):
                            self._verify(path, "windows-x64", which)

    def test_sdk_exclusions_fold_apple_and_importer_paths(self) -> None:
        cases = (
            ("PULP-SDK/LIB/LIBAUSDK.A", "Apple-only"),
            ("pulp-sdk/lib/AUSDK.LIB", "Apple-only"),
            ("pulp-sdk/external/audiounitsdk/old.hpp", "Apple-only"),
            ("PULP-SDK/BIN/BROWSER_CAPTURE-V1/old.js", "importer runtime matrix"),
            ("pulp-sdk/bin/JSX-RUNTIME /old.mjs", "importer runtime matrix"),
            ("pulp-sdk/bin/IMPORT-DESIGN./old.py", "importer runtime matrix"),
        )
        for member, error in cases:
            with self.subTest(member=member), tempfile.TemporaryDirectory() as td:
                path, _members = self._write(Path(td), "linux-x64", "sdk", "tar")
                add_tar_entry(path, self._tar_entry(member, "file"))
                with self.assertRaisesRegex(rac.ContentError, error):
                    self._verify(path, "linux-x64", "sdk")
        with tempfile.TemporaryDirectory() as td:
            path, _members = self._write(Path(td), "linux-x64", "sdk", "tar")
            with mock.patch.object(rac, "SDK_IMPORTER_RUNTIME_PREFIXES",
                                   tuple(p.upper() for p in rac.SDK_IMPORTER_RUNTIME_PREFIXES)):
                self._verify(path, "linux-x64", "sdk")

    def test_shipped_binaries_require_owner_execute(self) -> None:
        products = (("cli", "pulp"), ("cli", "browser_capture/node"),
                    ("sdk", "pulp-sdk/bin/pulp"), ("sdk", "pulp-sdk/bin/browser_capture-v1/node"))
        for which, member in products:
            for mode in (0o654, 0o645):
                with self.subTest(archive=which, member=member, mode=oct(mode)), tempfile.TemporaryDirectory() as td:
                    path, members = self._write(Path(td), "linux-x64", which, "tar")
                    self.assertIn(member, members)
                    write_archive(path, members, as_zip=False, platform="linux-x64",
                                  mode_overrides={member: mode})
                    with self.assertRaisesRegex(rac.ContentError, "non-executable"):
                        self._verify(path, "linux-x64", which)

    def test_required_product_directories_require_owner_search(self) -> None:
        for which, directory in (("cli", "browser_capture"), ("sdk", "pulp-sdk"),
                                 ("sdk", "pulp-sdk/include"), ("sdk", "PULP-SDK/INCLUDE.")):
            for mode in (0o755, 0o655):
                with self.subTest(archive=which, directory=directory, mode=oct(mode)), tempfile.TemporaryDirectory() as td:
                    path, _members = self._write(Path(td), "linux-x64", which, "tar")
                    info = self._tar_entry(directory, "dir")
                    info.mode = mode
                    add_tar_entry(path, info)
                    if mode == 0o755:
                        self._verify(path, "linux-x64", which)
                    else:
                        with self.assertRaisesRegex(rac.ContentError, "owner search"):
                            self._verify(path, "linux-x64", which)

    def test_required_sdk_files_require_owner_read(self) -> None:
        required = rac.required_sdk_members("linux-x64", rac.DEFAULT_MATRIX, VERSION)
        products = (
            next(name for name in sorted(required) if name.startswith("pulp-sdk/include/") and name.endswith(".hpp")),
            next(name for name in sorted(required) if name.startswith("pulp-sdk/lib/") and name.endswith(".a")),
        )
        for member in products:
            with self.subTest(member=member), tempfile.TemporaryDirectory() as td:
                path, members = self._write(Path(td), "linux-x64", "sdk", "tar")
                write_archive(path, members, as_zip=False, platform="linux-x64",
                              mode_overrides={member: 0o044})
                with self.assertRaisesRegex(rac.ContentError, "owner read"):
                    self._verify(path, "linux-x64", "sdk")

    def test_required_cli_runtime_files_require_owner_read(self) -> None:
        products = ("browser_capture/capture.mjs", rac.MATERIALIZED_BINDING_CONTRACT_CLI_MEMBER,
                    "browser_capture/interaction_plan_protocol.json")
        for platform in ("linux-x64", "darwin-arm64", "windows-x64"):
            for member in products:
                with self.subTest(platform=platform, member=member), tempfile.TemporaryDirectory() as td:
                    fmt = "zip" if platform.startswith("windows-") else "tar"
                    path, members = self._write(Path(td), platform, "cli", fmt)
                    self.assertIn(member, members)
                    for mode in (0o444, 0o044, 0o000):
                        with self.subTest(mode=oct(mode)):
                            write_archive(path, members, as_zip=fmt == "zip", platform=platform,
                                          mode_overrides={member: mode})
                            if mode & 0o400 or platform.startswith("windows-"):
                                self._verify(path, platform, "cli")
                            else:
                                with self.assertRaisesRegex(rac.ContentError, "owner read"):
                                    self._verify(path, platform, "cli")

    def test_library_inventory_folds_complete_filenames(self) -> None:
        for platform, fmt in (("linux-x64", "tar"), ("windows-x64", "zip"), ("windows-x64", "tar")):
            for stem in ("pulp-punctuation.", "pulp-punctuation "):
                with self.subTest(platform=platform, fmt=fmt, stem=stem), tempfile.TemporaryDirectory() as td:
                    matrix = replace(rac.DEFAULT_MATRIX,
                                     pulp_library_stems=rac.DEFAULT_MATRIX.pulp_library_stems | {stem})
                    path, members = self._write(Path(td), platform, "sdk", fmt)
                    members.add(rac.sdk_library_member(stem, platform))
                    write_archive(path, members, as_zip=fmt == "zip", platform=platform)
                    rac.verify_sdk_archive(path, platform, VERSION, SOURCE_SHA, matrix=matrix)


class ArchiveFramingRegression(unittest.TestCase):
    """Exercise stored bytes that forgiving archive readers otherwise ignore."""

    @staticmethod
    def _zip_bytes(entries, *, streaming=False, force_zip64=False, comment=b""):
        class NonSeekable(io.BytesIO):
            def seek(self, *_args):
                raise io.UnsupportedOperation("streaming archive")

        buffer = NonSeekable() if streaming else io.BytesIO()
        with zipfile.ZipFile(buffer, "w", compression=zipfile.ZIP_DEFLATED) as archive:
            archive.comment = comment
            # ZipFile.open(..., "w") is a binary writer; it takes no encoding=.
            open_entry = archive.open
            for name, payload in entries:
                with open_entry(name, "w", force_zip64=force_zip64) as entry:
                    entry.write(payload)
        return buffer.getvalue()

    @staticmethod
    def _tar_bytes(entries=(("file", b"x"),), *, fmt=tarfile.USTAR_FORMAT):
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode="w", format=fmt) as archive:
            for name, payload in entries:
                info = tarfile.TarInfo(name)
                info.size = len(payload)
                info.mode = 0o644
                archive.addfile(info, io.BytesIO(payload))
        return buffer.getvalue()

    @staticmethod
    def _validate(path, fmt):
        platform = "windows-x64" if fmt == "zip" else "linux-x64"
        decided = rac.require_archive_format(path, platform, sdk=True)
        with rac.Archive(path, decided):
            pass

    @staticmethod
    def _understate_last_zip_entry(raw):
        # Both headers describe one byte whose CRC is valid. The compressed
        # stream expands farther; ZipExtFile silently truncates it.
        data = bytearray(raw)
        with zipfile.ZipFile(io.BytesIO(raw)) as archive:
            local = archive.infolist()[-1].header_offset
        central = data.rfind(b"PK\x01\x02")
        crc = zlib.crc32(b"x").to_bytes(4, "little")
        data[local + 14:local + 18] = crc
        data[local + 22:local + 26] = (1).to_bytes(4, "little")
        data[central + 16:central + 20] = crc
        data[central + 24:central + 28] = (1).to_bytes(4, "little")
        return bytes(data)

    def test_zip_local_metadata_agrees_for_files_and_directories(self):
        for name, payload in (("file", b"payload"), ("extra/", b"")):
            for offset, width in ((6, 2), (8, 2), (14, 4), (18, 4), (22, 4)):
                with self.subTest(name=name, field=offset), tempfile.TemporaryDirectory() as td:
                    path = Path(td) / "archive.zip"
                    original = self._zip_bytes(((name, payload),))
                    path.write_bytes(original)
                    self._validate(path, "zip")
                    data = bytearray(original)
                    value = int.from_bytes(data[offset:offset + width], "little")
                    data[offset:offset + width] = (value ^ 2).to_bytes(width, "little")
                    path.write_bytes(data)
                    with self.assertRaises(rac.ContentError):
                        self._validate(path, "zip")

    def test_zip_flags_remain_supported_in_both_records(self):
        for name in ("file", "extra/"):
            for flag in (0x20, 0x40, 0x2000):
                with self.subTest(name=name, flag=flag), tempfile.TemporaryDirectory() as td:
                    path = Path(td) / "archive.zip"
                    data = bytearray(self._zip_bytes(((name, b""),)))
                    central = data.index(b"PK\x01\x02")
                    for offset in (6, central + 8):
                        data[offset:offset + 2] = flag.to_bytes(2, "little")
                    path.write_bytes(data)
                    with self.assertRaises(rac.ContentError):
                        self._validate(path, "zip")

    def test_zip_directories_check_names_and_empty_payloads(self):
        original = self._zip_bytes((("extra/", b""),))
        renamed = bytearray(original)
        renamed[30] = ord("Q")
        cases = {
            "different local name": bytes(renamed),
            "nonempty payload": self._zip_bytes((("extra/", b"x"),)),
        }
        for label, data in cases.items():
            with self.subTest(case=label), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.zip"
                path.write_bytes(original)
                self._validate(path, "zip")
                path.write_bytes(data)
                with self.assertRaises(rac.ContentError):
                    self._validate(path, "zip")

    def test_zip_descriptors_match_crc_and_sizes(self):
        original = self._zip_bytes((("file", b"payload"),), streaming=True)
        descriptor = original.index(b"PK\x07\x08")
        for field in (4, 8, 12):
            with self.subTest(field=field), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.zip"
                path.write_bytes(original)
                self._validate(path, "zip")
                data = bytearray(original)
                data[descriptor + field] ^= 1
                path.write_bytes(data)
                with self.assertRaises(rac.ContentError):
                    self._validate(path, "zip")

    def test_original_zip_names_are_checked_before_sanitizing(self):
        # Patch after writing: ZipInfo itself truncates NULs on construction.
        for name in ("file_ignored", "extra/_ignored"):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.zip"
                original = self._zip_bytes(((name, b""),))
                path.write_bytes(original)
                self._validate(path, "zip")
                raw_name = name.encode()
                invalid = raw_name.replace(b"_", b"\0")
                self.assertEqual(original.count(raw_name), 2)
                path.write_bytes(original.replace(raw_name, invalid))
                with self.assertRaisesRegex(rac.ContentError, "unsafe archive member path"):
                    self._validate(path, "zip")

    def test_zip_unicode_path_fields_cannot_override_safe_stored_names(self):
        for alternate in (b"file", b"file\0hidden", b"other", b"dir\\file"):
            with self.subTest(alternate=alternate), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.zip"
                info = zipfile.ZipInfo("file")
                field = b"\x01" + zlib.crc32(b"file").to_bytes(4, "little") + alternate
                info.extra = b"\x75\x70" + len(field).to_bytes(2, "little") + field
                with zipfile.ZipFile(path, "w") as archive:
                    archive.writestr(info, b"payload")
                if alternate == b"file":
                    self._validate(path, "zip")
                else:
                    with self.assertRaises(rac.ContentError):
                        self._validate(path, "zip")

    def test_zip_type_and_permission_extra_fields_are_refused(self):
        # ASi carries st_mode and a link target; the other fields can carry
        # links, device metadata or ACLs that external_attr does not describe.
        asi = (0o120777).to_bytes(2, "little") + (6).to_bytes(4, "little") + bytes(4) + b"target"
        fields = {
            0x756E: zlib.crc32(asi).to_bytes(4, "little") + asi,
            0x000D: bytes(12) + b"target",
            0x4453: b"security descriptor",
            0x4C41: b"ACL",
            0x5356: b"ACL",
        }
        for name in ("file", "extra/"):
            for tag, payload in fields.items():
                for record in ("local", "central"):
                    with self.subTest(name=name, tag=hex(tag), record=record), tempfile.TemporaryDirectory() as td:
                        path = Path(td) / "archive.zip"
                        info = zipfile.ZipInfo(name)
                        info.external_attr = (0o040755 if name.endswith("/") else 0o100644) << 16
                        info.extra = tag.to_bytes(2, "little") + len(payload).to_bytes(2, "little") + payload
                        with zipfile.ZipFile(path, "w") as archive:
                            archive.writestr(info, b"")
                        raw = path.read_bytes()
                        # Remove the field from one record, adjusting the
                        # directory's size/offset so only metadata is invalid.
                        data = bytearray(raw)
                        central = data.index(b"PK\x01\x02")
                        end = data.index(b"PK\x05\x06")
                        length = len(info.extra)
                        if record == "local":
                            extra = central + 46 + len(name)
                            data[central + 30:central + 32] = bytes(2)
                            size = int.from_bytes(data[end + 12:end + 16], "little")
                            data[end + 12:end + 16] = (size - length).to_bytes(4, "little")
                        else:
                            extra = 30 + len(name)
                            data[28:30] = bytes(2)
                            data[end + 16:end + 20] = (central - length).to_bytes(4, "little")
                        del data[extra:extra + length]
                        path.write_bytes(self._zip_bytes(((name, b""),)))
                        self._validate(path, "zip")
                        path.write_bytes(data)
                        with self.assertRaisesRegex(rac.ContentError, "unsupported ZIP extra field"):
                            self._validate(path, "zip")

    def test_zip_supported_extra_fields_preserve_safe_metadata(self):
        fields = {
            0x000A: bytes(4) + b"\x01\x00\x18\x00" + bytes(24),
            0x5455: b"\x01" + bytes(4),
            0x5855: bytes(12),
            0x7855: bytes(4),
            0x7875: b"\x01\x04" + bytes(4) + b"\x04" + bytes(4),
            0x6375: b"\x01" + bytes(4) + b"release",
        }
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            for tag, payload in fields.items():
                with self.subTest(tag=hex(tag)):
                    info = zipfile.ZipInfo("file")
                    info.extra = tag.to_bytes(2, "little") + len(payload).to_bytes(2, "little") + payload
                    with zipfile.ZipFile(path, "w") as archive:
                        archive.writestr(info, b"x")
                    self._validate(path, "zip")

    def test_zip_ntfs_extra_fields_allow_only_timestamps(self):
        for payload in (bytes(4) + b"\x02\x00\x04\x00" + bytes(4),
                        bytes(4) + b"\x01\x00\x18\x00" + bytes(24) + b"\x02\x00\x00\x00"):
            with self.subTest(payload=payload), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.zip"
                info = zipfile.ZipInfo("file")
                info.extra = b"\x0a\x00" + len(payload).to_bytes(2, "little") + payload
                with zipfile.ZipFile(path, "w") as archive:
                    archive.writestr(info, b"x")
                with self.assertRaisesRegex(rac.ContentError, "unsupported ZIP NTFS metadata"):
                    self._validate(path, "zip")

    def test_tar_headers_padding_and_terminators_are_complete(self):
        raw = self._tar_bytes()
        cases = {
            "missing terminator": raw[:1024],
            "one zero block": raw[:1536],
            "partial final block": raw[:2047],
            "invalid next header": raw[:1024] + b"X" * 512 + raw[1536:],
            "nonzero payload padding": raw[:513] + b"X" + raw[514:],
            "data after terminator": raw + b"x",
        }
        for label, data in cases.items():
            with self.subTest(case=label), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.tar.gz"
                path.write_bytes(gzip.compress(raw))
                self._validate(path, "tar")
                path.write_bytes(gzip.compress(data))
                with self.assertRaises(rac.ContentError):
                    self._validate(path, "tar")

    def test_entry_count_limits_precede_inventory_materialization(self):
        for fmt in ("zip", "tar"):
            with self.subTest(fmt=fmt), tempfile.TemporaryDirectory() as td:
                path = Path(td) / ("archive.zip" if fmt == "zip" else "archive.tar.gz")
                entries = (("first", b"x"), ("second", b"x"))
                raw = self._zip_bytes(entries) if fmt == "zip" else gzip.compress(self._tar_bytes(entries))
                path.write_bytes(raw)
                self._validate(path, fmt)
                inventory = mock.patch.object(
                    rac.zipfile, "ZipFile",
                    side_effect=AssertionError("ZIP inventory constructed before count limit"),
                ) if fmt == "zip" else mock.patch.object(
                    rac.tarfile, "open",
                    side_effect=AssertionError("TAR inventory constructed before count limit"),
                )
                with mock.patch.object(rac, "MAX_ARCHIVE_ENTRIES", 1), inventory:
                    with self.assertRaisesRegex(rac.ContentError, "entries exceeds"):
                        self._validate(path, fmt)

    def test_zip_metadata_budget_precedes_library_allocation(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            path.write_bytes(self._zip_bytes((("file", b"payload"),)))
            self._validate(path, "zip")
            with mock.patch.object(rac, "MAX_ARCHIVE_METADATA_BYTES", 16, create=True), mock.patch.object(
                rac.zipfile, "ZipFile", side_effect=AssertionError("central directory allocated before limit"),
            ):
                with self.assertRaisesRegex(rac.ContentError, "central metadata exceeds"):
                    self._validate(path, "zip")

    def test_tar_extension_chain_is_bounded_before_library_parsing(self):
        for kind, payload in ((tarfile.GNUTYPE_LONGNAME, b"file\0"),
                              (tarfile.SOLARIS_XHDTYPE, b"13 path=file\n")):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.tar.gz"
                extension = tarfile.TarInfo("././@LongLink")
                extension.type = kind
                extension.size = len(payload)
                record = extension.tobuf(format=tarfile.GNU_FORMAT) + payload + bytes(-len(payload) % 512)
                raw = record * 9 + self._tar_bytes()
                path.write_bytes(gzip.compress(raw))
                with mock.patch.object(rac.tarfile, "open", side_effect=AssertionError("extension recursion reached")):
                    with self.assertRaisesRegex(rac.ContentError, "consecutive TAR metadata"):
                        self._validate(path, "tar")

    @staticmethod
    def _pax_record(kind, fields):
        payload = b""
        for key, value in fields:
            text = f" {key}={value}\n".encode()
            length = len(text) + 1
            while len(str(length)) + len(text) != length:
                length = len(str(length)) + len(text)
            payload += str(length).encode() + text
        info = tarfile.TarInfo("pax")
        info.type = kind
        info.size = len(payload)
        return info.tobuf() + payload + bytes(-len(payload) % 512)

    def test_tar_gnu_and_pax_path_extensions_must_agree(self):
        for kind in (tarfile.XHDTYPE, tarfile.XGLTYPE, tarfile.SOLARIS_XHDTYPE):
            for gnu_first in (False, True):
                for alternate in ("chosen", "different"):
                    with self.subTest(kind=kind, gnu_first=gnu_first, alternate=alternate), tempfile.TemporaryDirectory() as td:
                        path = Path(td) / "archive.tar.gz"
                        payload = b"chosen\0"
                        info = tarfile.TarInfo("././@LongLink")
                        info.type = tarfile.GNUTYPE_LONGNAME
                        info.size = len(payload)
                        gnu = info.tobuf(format=tarfile.GNU_FORMAT) + payload + bytes(-len(payload) % 512)
                        pax = self._pax_record(kind, [("path", alternate)])
                        extensions = gnu + pax if gnu_first else pax + gnu
                        path.write_bytes(gzip.compress(extensions + self._tar_bytes()))
                        if alternate == "chosen":
                            self._validate(path, "tar")
                        else:
                            with self.assertRaisesRegex(rac.ContentError, "conflicting TAR pathname extensions"):
                                self._validate(path, "tar")

    def test_tar_pax_conflicting_repeated_path_and_size_are_refused(self):
        for kind in (tarfile.XHDTYPE, tarfile.XGLTYPE, tarfile.SOLARIS_XHDTYPE):
            for key, safe, different in (("path", "file", "../hidden"),
                                         ("path", "file", "other"),
                                         ("path", "file", ""),
                                         ("size", "1", "0"),
                                         ("size", "1", "")):
                with self.subTest(kind=kind, key=key, different=different), tempfile.TemporaryDirectory() as td:
                    path = Path(td) / "archive.tar.gz"
                    control = self._pax_record(kind, [(key, safe), (key, safe)])
                    path.write_bytes(gzip.compress(control + self._tar_bytes()))
                    self._validate(path, "tar")
                    for values in ((different, safe), (safe, different)):
                        with self.subTest(values=values):
                            extension = self._pax_record(kind, [(key, value) for value in values])
                            path.write_bytes(gzip.compress(extension + self._tar_bytes()))
                            with self.assertRaisesRegex(rac.ContentError, "conflicting duplicate TAR PAX"):
                                self._validate(path, "tar")

    def test_tar_pax_permission_metadata_is_refused(self):
        keys = (
            "SCHILY.acl.access", "SCHILY.acl.default", "SCHILY.acl.ace",
            "SUN.acl", "LIBARCHIVE.acl.access",
            "SCHILY.xattr", "SCHILY.xattr.system.posix_acl_access",
            "SCHILY.xattr.system.posix_acl_default", "SCHILY.xattr.security.capability",
            "LIBARCHIVE.xattr.system.posix_acl_access",
            "LIBARCHIVE.xattr.system.posix_acl_default", "LIBARCHIVE.xattr.security.capability",
            "LIBARCHIVE.xattr.security%2Ecapability",
            "SCHILY.fflags", "LIBARCHIVE.fflags",
        )
        for kind in (tarfile.XHDTYPE, tarfile.XGLTYPE, tarfile.SOLARIS_XHDTYPE):
            with self.subTest(kind=kind), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "pax.tar.gz"
                control = self._pax_record(kind, [("comment", "release"), ("mtime", "123")])
                path.write_bytes(gzip.compress(control + self._tar_bytes()))
                self._validate(path, "tar")
                for key in keys:
                    for values in (("user::rwx,group::rwx,other::rwx",), ("",),
                                   ("user::rwx,group::rwx,other::rwx", "")):
                        with self.subTest(key=key, values=values):
                            extension = self._pax_record(kind, [(key, value) for value in values])
                            path.write_bytes(gzip.compress(extension + self._tar_bytes()))
                            with self.assertRaisesRegex(rac.ContentError, "permission-affecting TAR PAX"):
                                self._validate(path, "tar")

    def test_tar_pax_globals_cannot_change_while_local_header_is_pending(self):
        for local_kind in (tarfile.XHDTYPE, tarfile.SOLARIS_XHDTYPE):
            for local_fields in ([], [("comment", "release")]):
                for key, before, after in (("size", "0", "1"),
                                           ("path", "old", "file"),
                                           ("size", None, "1")):
                    with self.subTest(kind=local_kind, local=local_fields, key=key, before=before), tempfile.TemporaryDirectory() as td:
                        path = Path(td) / "archive.tar.gz"
                        initial = self._pax_record(tarfile.XGLTYPE, [(key, before)]) if before is not None else b""
                        local = self._pax_record(local_kind, local_fields)
                        changed = self._pax_record(tarfile.XGLTYPE, [(key, after)])
                        # Updating globals before a local snapshot, and
                        # repeating the same values after it, remain valid.
                        control = initial + changed + local + changed + self._tar_bytes()
                        path.write_bytes(gzip.compress(control))
                        self._validate(path, "tar")
                        path.write_bytes(gzip.compress(initial + local + changed + self._tar_bytes()))
                        with self.assertRaisesRegex(rac.ContentError, "global TAR PAX.*pending"):
                            self._validate(path, "tar")

    def test_tar_local_pax_cannot_override_a_global_snapshot(self):
        for kind in (tarfile.XHDTYPE, tarfile.SOLARIS_XHDTYPE):
            for key, before, after in (("size", "1", "0"), ("path", "old", "file")):
                with self.subTest(kind=kind, key=key), tempfile.TemporaryDirectory() as td:
                    path = Path(td) / "archive.tar.gz"
                    initial = self._pax_record(tarfile.XGLTYPE, [(key, before)])
                    # Equal nested overrides agree with the global snapshot.
                    control = self._pax_record(kind, [(key, before)])
                    outer = self._pax_record(kind, [])
                    path.write_bytes(gzip.compress(initial + outer + control + self._tar_bytes()))
                    rac._require_tar_framing(path)
                    changed = self._pax_record(kind, [(key, after)])
                    # A zero-filled body is valid framing under either size;
                    # only interpretation agreement can reject the mismatch.
                    raw = initial + outer + changed + self._tar_bytes((("file", b"\0"),))
                    path.write_bytes(gzip.compress(raw))
                    with self.assertRaisesRegex(rac.ContentError, "conflicting local TAR PAX"):
                        rac._require_tar_framing(path)

    def test_archive_path_depth_and_folded_ancestors_are_bounded(self):
        # Exercise the actual public archive reader in both formats. The
        # boundary stays small enough to test without a timing assertion.
        limit = 128
        parent = "/".join(["Dir"] * (limit - 1))
        leaf = parent + "/file"
        for fmt in ("zip", "tar"):
            with self.subTest(fmt=fmt), tempfile.TemporaryDirectory() as td:
                path = Path(td) / ("archive.zip" if fmt == "zip" else "archive.tar.gz")

                def write(entries):
                    raw = self._zip_bytes(entries) if fmt == "zip" else gzip.compress(
                        self._tar_bytes(entries, fmt=tarfile.PAX_FORMAT))
                    path.write_bytes(raw)

                write(((leaf, b"x"), (parent + "/sibling", b"x")))
                self._validate(path, fmt)
                for entries in (((parent.lower(), b"x"), (leaf, b"x")),
                                ((leaf, b"x"), (parent.lower(), b"x"))):
                    write(entries)
                    with self.assertRaisesRegex(rac.ContentError, "lies under the file"):
                        self._validate(path, fmt)
                write(((leaf + "/too-deep", b"x"),))
                with self.assertRaisesRegex(rac.ContentError, "path depth exceeds"):
                    self._validate(path, fmt)

    def test_tar_stored_directory_paths_allow_only_one_trailing_slash(self):
        for encoding in ("ustar", "v7", "prefix", "gnu", "pax", "global-pax", "solaris-pax"):
            for name in ("extra/", "extra//", "extra///", "extra//nested/"):
                with self.subTest(encoding=encoding, name=name), tempfile.TemporaryDirectory() as td:
                    path = Path(td) / "archive.tar.gz"
                    info = tarfile.TarInfo(name if encoding in ("ustar", "v7", "prefix") else "placeholder/")
                    info.type = tarfile.AREGTYPE if encoding == "v7" else tarfile.DIRTYPE
                    if encoding == "prefix":
                        info.name = "prefix/" * 20 + name
                    extension = b""
                    if encoding == "gnu":
                        payload = name.encode() + b"\0"
                        longname = tarfile.TarInfo("././@LongLink")
                        longname.type = tarfile.GNUTYPE_LONGNAME
                        longname.size = len(payload)
                        extension = longname.tobuf(format=tarfile.GNU_FORMAT) + payload + bytes(-len(payload) % 512)
                    elif encoding in ("pax", "global-pax", "solaris-pax"):
                        kind = {"pax": tarfile.XHDTYPE, "global-pax": tarfile.XGLTYPE,
                                "solaris-pax": tarfile.SOLARIS_XHDTYPE}[encoding]
                        extension = self._pax_record(kind, [("path", name)])
                    raw = extension + info.tobuf(format=tarfile.USTAR_FORMAT) + bytes(1024)
                    path.write_bytes(gzip.compress(raw))
                    if name == "extra/":
                        self._validate(path, "tar")
                    else:
                        with self.assertRaisesRegex(rac.ContentError, "unsafe archive member path"):
                            self._validate(path, "tar")

    def test_tar_name_overrides_do_not_hide_unsafe_base_paths(self):
        for kind in (tarfile.XHDTYPE, tarfile.XGLTYPE, tarfile.SOLARIS_XHDTYPE,
                     tarfile.GNUTYPE_LONGNAME):
            if kind == tarfile.GNUTYPE_LONGNAME:
                payload = b"safe/file\0"
                info = tarfile.TarInfo("././@LongLink")
                info.type = kind
                info.size = len(payload)
                extension = info.tobuf(format=tarfile.GNU_FORMAT) + payload + bytes(-len(payload) % 512)
            else:
                extension = self._pax_record(kind, [("path", "safe/file")])
            for base in ("/escape", "../escape", "dir/../escape", "dir\\escape",
                         "/" + "p/" * 60 + "file", "../" + "p/" * 60 + "file"):
                with self.subTest(kind=kind, base=base), tempfile.TemporaryDirectory() as td:
                    path = Path(td) / "archive.tar.gz"
                    path.write_bytes(gzip.compress(extension + self._tar_bytes()))
                    self._validate(path, "tar")
                    raw = extension + self._tar_bytes(((base, b"x"),))
                    path.write_bytes(gzip.compress(raw))
                    # The effective name alone appears harmless to tarfile.
                    with tarfile.open(path, "r:gz") as archive:
                        self.assertEqual(archive.getnames(), ["safe/file"])
                    with self.assertRaisesRegex(rac.ContentError, "unsafe archive member path"):
                        self._validate(path, "tar")

    @classmethod
    def _tar_path_extension(cls, kind, name):
        if kind != tarfile.GNUTYPE_LONGNAME:
            return cls._pax_record(kind, [("path", name)])
        payload = name.encode() + b"\0"
        info = tarfile.TarInfo("././@LongLink")
        info.type = kind
        info.size = len(payload)
        return info.tobuf(format=tarfile.GNU_FORMAT) + payload + bytes(-len(payload) % 512)

    @staticmethod
    def _windows_sdk_tar_prefix(root):
        _cli, sdk = make_platform(root, "windows-x64")
        path = root / rac.sdk_asset_name("windows-x64")
        write_archive(path, sdk, as_zip=False, platform="windows-x64")
        rac.verify_sdk_archive(path, "windows-x64", VERSION, SOURCE_SHA)
        with tarfile.open(path, "r:gz") as archive:
            last = archive.getmembers()[-1]
            end = last.offset_data + (last.size + 511) // 512 * 512
        return path, gzip.decompress(path.read_bytes())[:end]

    def test_windows_sdk_tar_name_overrides_validate_every_stored_path(self):
        with tempfile.TemporaryDirectory() as td:
            path, prefix = self._windows_sdk_tar_prefix(Path(td))
            for kind in (tarfile.XHDTYPE, tarfile.XGLTYPE, tarfile.SOLARIS_XHDTYPE,
                         tarfile.GNUTYPE_LONGNAME):
                extension = self._tar_path_extension(kind, "extra/")
                for base in ("valid/", "CON/", "bad?/", "NUL/" + "prefix/" * 20 + "leaf/"):
                    with self.subTest(kind=kind, base=base):
                        info = tarfile.TarInfo(base)
                        info.type = tarfile.DIRTYPE
                        raw = prefix + extension + info.tobuf(format=tarfile.USTAR_FORMAT) + bytes(1024)
                        path.write_bytes(gzip.compress(raw))
                        with tarfile.open(path, "r:gz") as archive:
                            self.assertEqual(archive.getnames()[-1], "extra")
                        if base == "valid/":
                            rac.verify_sdk_archive(path, "windows-x64", VERSION, SOURCE_SHA)
                        else:
                            with self.assertRaisesRegex(rac.ContentError, "unsafe Windows archive member path"):
                                rac.verify_sdk_archive(path, "windows-x64", VERSION, SOURCE_SHA)
            # A local PAX path can hide a global path from the effective
            # inventory without making the stored global name extractable.
            for alternate in ("valid/", "CON/", "bad?/", "a" * 256 + "/"):
                with self.subTest(global_path=alternate):
                    extensions = (self._tar_path_extension(tarfile.XGLTYPE, alternate)
                                  + self._tar_path_extension(tarfile.XHDTYPE, "extra/"))
                    info = tarfile.TarInfo("placeholder/")
                    info.type = tarfile.DIRTYPE
                    path.write_bytes(gzip.compress(prefix + extensions + info.tobuf() + bytes(1024)))
                    if alternate == "valid/":
                        rac.verify_sdk_archive(path, "windows-x64", VERSION, SOURCE_SHA)
                    else:
                        with self.assertRaisesRegex(rac.ContentError, "unsafe Windows archive member path"):
                            rac.verify_sdk_archive(path, "windows-x64", VERSION, SOURCE_SHA)

    def test_windows_component_length_counts_utf16_units(self):
        with tempfile.TemporaryDirectory() as td:
            path, prefix = self._windows_sdk_tar_prefix(Path(td))
            for kind in (tarfile.XHDTYPE, tarfile.XGLTYPE, tarfile.SOLARIS_XHDTYPE,
                         tarfile.GNUTYPE_LONGNAME):
                for component, units in (("a" * 255, 255), ("a" * 256, 256),
                                         ("\U0001f600" * 127 + "a", 255), ("\U0001f600" * 128, 256)):
                    with self.subTest(kind=kind, units=units, component=component):
                        info = tarfile.TarInfo("placeholder/")
                        info.type = tarfile.DIRTYPE
                        extension = self._tar_path_extension(kind, component + "/")
                        path.write_bytes(gzip.compress(prefix + extension + info.tobuf() + bytes(1024)))
                        if units == 255:
                            rac.verify_sdk_archive(path, "windows-x64", VERSION, SOURCE_SHA)
                        else:
                            with self.assertRaisesRegex(rac.ContentError, "Windows.*component.*255"):
                                rac.verify_sdk_archive(path, "windows-x64", VERSION, SOURCE_SHA)

    def test_archive_path_node_budget_bounds_distinct_deep_paths(self):
        # Scale down the total budget, retaining the attack's maximum depth
        # and distinct first components, so an unbounded trie fails cheaply.
        depth = rac.MAX_ARCHIVE_PATH_DEPTH
        entries = tuple((f"root{i}/" + "d/" * (depth - 2) + "file", b"x")
                        for i in range(3))
        limit = 1 + 2 * depth  # root plus two disjoint paths
        for fmt in ("zip", "tar"):
            with self.subTest(fmt=fmt), tempfile.TemporaryDirectory() as td:
                path = Path(td) / ("archive.zip" if fmt == "zip" else "archive.tar.gz")

                def write(items):
                    raw = self._zip_bytes(items) if fmt == "zip" else gzip.compress(
                        self._tar_bytes(items, fmt=tarfile.PAX_FORMAT))
                    path.write_bytes(raw)

                with mock.patch.object(rac, "MAX_ARCHIVE_PATH_NODES", limit), mock.patch.object(
                    rac, "_ArchivePathNode", wraps=rac._ArchivePathNode,
                ) as nodes:
                    write(entries[:2])
                    self._validate(path, fmt)
                    self.assertEqual(nodes.call_count, limit)
                    nodes.reset_mock()
                    write(entries)
                    with self.assertRaisesRegex(rac.ContentError, "archive path nodes exceeds"):
                        self._validate(path, fmt)
                    self.assertEqual(nodes.call_count, limit)

    def test_tar_pax_sizes_and_global_metadata_are_bounded(self):
        record = self._pax_record

        cases = {
            "conflicting local sizes": record(tarfile.XHDTYPE, [("size", "1")]) + record(tarfile.XHDTYPE, [("size", "2")]) + self._tar_bytes(),
            "global size hides next header": record(tarfile.XGLTYPE, [("size", "513")]) + self._tar_bytes(),
            "repeated global allocation": record(tarfile.XGLTYPE, [("comment", "x" * 100)]) + self._tar_bytes((("first", b"x"), ("second", b"x"))),
        }
        for label, raw in cases.items():
            with self.subTest(case=label), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.tar.gz"
                path.write_bytes(gzip.compress(raw))
                with mock.patch.object(rac, "MAX_ARCHIVE_METADATA_BYTES", 256, create=True), mock.patch.object(
                    rac.tarfile, "open", side_effect=AssertionError("unsafe PAX inventory materialized"),
                ):
                    with self.assertRaises(rac.ContentError):
                        self._validate(path, "tar")
        # Global non-size metadata is a normal PAX feature and remains valid.
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.tar.gz"
            path.write_bytes(gzip.compress(record(tarfile.XGLTYPE, [("comment", "release")]) + self._tar_bytes()))
            self._validate(path, "tar")

    def test_gzip_precheck_bounds_actual_decompressed_bytes(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.tar.gz"
            path.write_bytes(gzip.compress(bytes(100_000)))
            with mock.patch.object(rac, "MAX_ARCHIVE_ENTRIES", 1), mock.patch.object(rac, "MAX_ARCHIVE_TOTAL_BYTES", 128):
                with self.assertRaises(rac.ContentError):
                    rac._require_single_gzip_member(path)

    def test_zip_payload_validation_streams_without_whole_entry_reads(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            path.write_bytes(self._zip_bytes((("file", b"x" * 100_000),)))
            with mock.patch.object(rac.zipfile.ZipFile, "read", side_effect=AssertionError("unbounded whole-entry read")):
                self._validate(path, "zip")

    def test_zip_actual_output_enforces_per_entry_limit(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            path.write_bytes(self._understate_last_zip_entry(self._zip_bytes((("file", b"x" * 32),))))
            with mock.patch.object(rac, "MAX_ARCHIVE_ENTRY_BYTES", 16), mock.patch.object(rac, "MAX_ARCHIVE_TOTAL_BYTES", 1000):
                with self.assertRaisesRegex(rac.ContentError, "per-entry size limit"):
                    self._validate(path, "zip")

    def test_zip_actual_output_enforces_cumulative_limit(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            path.write_bytes(self._understate_last_zip_entry(
                self._zip_bytes((("first", b"x" * 12), ("second", b"x" * 12)))
            ))
            with mock.patch.object(rac, "MAX_ARCHIVE_ENTRY_BYTES", 20), mock.patch.object(rac, "MAX_ARCHIVE_TOTAL_BYTES", 20):
                with self.assertRaisesRegex(rac.ContentError, "total uncompressed size"):
                    self._validate(path, "zip")

    def test_tar_entry_size_limit_precedes_inventory_materialization(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.tar.gz"
            path.write_bytes(gzip.compress(self._tar_bytes((("file", b"x" * 32),))))
            with mock.patch.object(rac, "MAX_ARCHIVE_ENTRY_BYTES", 16), mock.patch.object(
                rac.tarfile, "open", side_effect=AssertionError("inventory constructed before size limit"),
            ):
                with self.assertRaisesRegex(rac.ContentError, "per-entry size limit"):
                    self._validate(path, "tar")

    def test_zip_end_records_account_for_every_remaining_byte(self):
        original = self._zip_bytes((("file", b"payload"),), comment=b"comment")
        count_mismatch = bytearray(original)
        eocd = count_mismatch.rfind(b"PK\x05\x06")
        count_mismatch[eocd + 8:eocd + 12] = b"\x02\0\x02\0"
        cases = {
            "trailing bytes": original + b"junk",
            "truncated declared comment": original[:-1],
            "wrong entry counts": bytes(count_mismatch),
            "ambiguous comment": self._zip_bytes((("file", b"payload"),), comment=b"PK\x05\x06" + bytes(18)),
        }
        for label, data in cases.items():
            with self.subTest(case=label), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.zip"
                path.write_bytes(original)
                self._validate(path, "zip")
                path.write_bytes(data)
                with self.assertRaises(rac.ContentError):
                    self._validate(path, "zip")

    def test_zip64_end_records_match_the_library_extent(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            with mock.patch.object(zipfile, "ZIP64_LIMIT", 1):
                original = self._zip_bytes((("file", b"payload"),), streaming=True, force_zip64=True)
            path.write_bytes(original)
            self._validate(path, "zip")
            data = bytearray(original)
            end64 = data.index(b"PK\x06\x06")
            locator = data.index(b"PK\x06\x07")
            # A padded ZIP64 end record has a different meaning to a reader
            # that assumes its final 56 bytes contain the fixed end record.
            data[end64 + 4:end64 + 12] = (45).to_bytes(8, "little")
            data[locator:locator] = b"X"
            path.write_bytes(data)
            with mock.patch.object(rac.zipfile, "ZipFile", side_effect=AssertionError("ambiguous end record allocated")):
                with self.assertRaises(rac.ContentError):
                    self._validate(path, "zip")

    def test_central_zip64_fields_are_unique_and_match_the_header(self):
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            with mock.patch.object(zipfile, "ZIP64_LIMIT", 1):
                original = self._zip_bytes((("file", b"payload"),), force_zip64=True)
            path.write_bytes(original)
            self._validate(path, "zip")  # the valid ZIP64 control
            central = original.index(b"PK\x01\x02")
            extra_size = int.from_bytes(original[central + 30:central + 32], "little")
            name_size = int.from_bytes(original[central + 28:central + 30], "little")
            extra_at = central + 46 + name_size
            self.assertGreaterEqual(extra_size, 12)
            zip64 = original[extra_at:extra_at + extra_size]
            self.assertEqual(zip64[:2], b"\x01\x00")
            def grow(extra_bytes, replace_length=None):
                data = bytearray(original)
                data[extra_at:extra_at + extra_size] = extra_bytes
                delta = len(extra_bytes) - extra_size
                data[central + 30:central + 32] = len(extra_bytes).to_bytes(2, "little")
                end64 = data.index(b"PK\x06\x06")
                locator = data.index(b"PK\x06\x07")
                data[end64 + 40:end64 + 48] = (int.from_bytes(data[end64 + 40:end64 + 48], "little") + delta).to_bytes(8, "little")
                data[locator + 8:locator + 16] = (int.from_bytes(data[locator + 8:locator + 16], "little") + delta).to_bytes(8, "little")
                eocd = data.rindex(b"PK\x05\x06")
                if int.from_bytes(data[eocd + 12:eocd + 16], "little") != 0xFFFFFFFF:
                    data[eocd + 12:eocd + 16] = (int.from_bytes(data[eocd + 12:eocd + 16], "little") + delta).to_bytes(4, "little")
                return bytes(data)
            body = zip64[4:]
            duplicate = zip64 + b"\x01\x00" + len(body).to_bytes(2, "little") + body
            wrong_length = b"\x01\x00" + (len(body) + 8).to_bytes(2, "little") + body + bytes(8)
            wrong_value = bytearray(zip64)
            wrong_value[4:12] = (int.from_bytes(wrong_value[4:12], "little") + 1).to_bytes(8, "little")
            for label, extra_bytes, message in (
                ("duplicate", duplicate, "duplicate ZIP64"),
                ("surplus value", wrong_length, "contradictory ZIP64"),
                ("wrong value", bytes(wrong_value), "central ZIP64 sizes disagree"),
            ):
                with self.subTest(label):
                    path.write_bytes(grow(extra_bytes))
                    with self.assertRaisesRegex(rac.ContentError, message):
                        self._validate(path, "zip")

    def test_local_zip64_field_length_matches_the_header_sentinels(self):
        def field(*values):
            body = b"".join(value.to_bytes(8, "little") for value in values)
            return b"\x01\x00" + len(body).to_bytes(2, "little") + body
        sentinel = 0xFFFFFFFF
        self.assertEqual(rac._zip64_local_sizes(field(7, 7), sentinel, sentinel), (7, 7))
        self.assertEqual(rac._zip64_local_sizes(field(5, 7), 5, sentinel), (5, 7))
        self.assertEqual(rac._zip64_local_sizes(b"", 5, 5), (5, 5))
        for label, extra, size, compressed in (
            ("surplus value", field(7, 9, 1), 5, sentinel),
            ("field without sentinel", field(7), 5, 5),
            ("short field", field(7), sentinel, sentinel),
            ("single size for one sentinel", field(7), 5, sentinel),
            ("redundant size disagrees", field(6, 7), 5, sentinel),
            ("redundant compressed disagrees", field(7, 6), sentinel, 5),
        ):
            with self.subTest(label), self.assertRaises(rac.ContentError):
                rac._zip64_local_sizes(extra, size, compressed)

    def test_present_empty_zip64_fields_are_not_absent_fields(self):
        empty = b"\x01\x00\x00\x00"
        header = bytearray(46)
        for start in (20, 24, 42):
            header[start:start + 4] = (5).to_bytes(4, "little")
        rac._validate_central_zip64(b"", bytes(header))  # absent, no sentinel: valid
        with self.assertRaisesRegex(rac.ContentError, "contradictory ZIP64"):
            rac._validate_central_zip64(empty, bytes(header))
        self.assertEqual(rac._zip64_local_sizes(b"", 5, 5), (5, 5))
        with self.assertRaisesRegex(rac.ContentError, "contradictory ZIP64"):
            rac._zip64_local_sizes(empty, 5, 5)

    def test_tar_directory_stored_size_must_be_zero_despite_a_pax_override(self):
        def archive(stored_size):
            record = b"10 size=0\n"
            pax = tarfile.TarInfo("d/")
            pax.type = tarfile.XHDTYPE
            pax.size = len(record)
            directory = tarfile.TarInfo("d/")
            directory.type = tarfile.DIRTYPE
            directory.mode = 0o755
            directory.size = stored_size
            return gzip.compress(
                pax.tobuf(tarfile.USTAR_FORMAT) + record.ljust(512, b"\0")
                + directory.tobuf(tarfile.USTAR_FORMAT) + bytes(1024)
            )
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.tar.gz"
            path.write_bytes(archive(0))
            self._validate(path, "tar")  # control: stored and effective sizes agree
            path.write_bytes(archive(5))
            with self.assertRaisesRegex(rac.ContentError, "nonempty TAR directory"):
                self._validate(path, "tar")

    def test_tar_stored_negative_size_is_refused_before_pax_override(self):
        for kind in (tarfile.XHDTYPE, tarfile.SOLARIS_XHDTYPE):
            for file_type in (tarfile.REGTYPE, tarfile.AREGTYPE):
                for payload in (b"", b"payload"):
                    with self.subTest(kind=kind, file_type=file_type, payload=payload), tempfile.TemporaryDirectory() as td:
                        path = Path(td) / "archive.tar.gz"
                        extension = self._pax_record(kind, [("size", str(len(payload)))])

                        def write(stored_size):
                            info = tarfile.TarInfo("file")
                            info.type = file_type
                            info.mode = 0o644
                            info.size = stored_size
                            header = info.tobuf(tarfile.GNU_FORMAT)
                            self.assertEqual(tarfile.TarInfo.frombuf(header, "utf-8", "strict").size, stored_size)
                            path.write_bytes(gzip.compress(
                                extension + header + payload + bytes(-len(payload) % 512) + bytes(1024)
                            ))

                        # Valid PAX sizes may differ from the nonnegative base size.
                        for stored_size in (0, len(payload), 1024):
                            write(stored_size)
                            self._validate(path, "tar")
                            with rac.Archive(path, "tar") as archive:
                                self.assertEqual(archive.read("file"), payload)
                        write(-1)
                        with self.assertRaisesRegex(rac.ContentError, "negative TAR payload size"), mock.patch.object(
                            rac.tarfile, "open", side_effect=AssertionError("invalid stored size reached inventory"),
                        ):
                            self._validate(path, "tar")

    def test_commentless_zip_whose_end_record_field_holds_the_marker_is_accepted(self):
        raw = self._zip_bytes((("file", b"x"),))
        central = raw[raw.index(b"PK\x01\x02"):raw.rindex(b"PK\x05\x06")]
        offset = int.from_bytes(b"PK\x05\x06", "little")  # the central offset spells the marker
        end = b"PK\x05\x06" + struct.pack("<4H2IH", 0, 0, 1, 1, len(central), offset, 0)
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            with path.open("wb") as handle:
                handle.seek(offset)  # sparse prefix
                handle.write(central + end)
            with path.open("rb") as handle:
                handle.seek(-22 + 16, os.SEEK_END)
                self.assertEqual(handle.read(4), b"PK\x05\x06")
            rac._require_zip_directory(path)
            # An ambiguous comment is still refused.
            bad = end[:-2] + (3).to_bytes(2, "little") + b"abc"
            with path.open("wb") as handle:
                handle.seek(offset)
                handle.write(central + bad[:-5] + b"PK\x05\x06" + bad[-5:])
            with self.assertRaises(rac.ContentError):
                rac._require_zip_directory(path)

    def test_valid_streaming_zip64_and_extended_tar_archives(self):
        for force_zip64 in (False, True):
            with self.subTest(zip64=force_zip64), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.zip"
                path.write_bytes(self._zip_bytes(
                    (("extra/", b""), ("extra/file", b"payload")),
                    streaming=True, force_zip64=force_zip64, comment=b"release",
                ))
                self._validate(path, "zip")
                with rac.Archive(path, "zip") as archive:
                    self.assertEqual(archive.read("extra/file"), b"payload")
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "archive.zip"
            with mock.patch.object(zipfile, "ZIP64_LIMIT", 1):
                raw = self._zip_bytes((("file", b"payload"),), streaming=True, force_zip64=True)
            self.assertIn(b"PK\x06\x06", raw)
            path.write_bytes(raw)
            self._validate(path, "zip")
        for fmt in (tarfile.GNU_FORMAT, tarfile.PAX_FORMAT):
            with self.subTest(tar_format=fmt), tempfile.TemporaryDirectory() as td:
                path = Path(td) / "archive.tar.gz"
                name = "directory/" + "long-name-" * 20
                path.write_bytes(gzip.compress(self._tar_bytes(((name, b"payload"),), fmt=fmt)))
                self._validate(path, "tar")
                with rac.Archive(path, "tar") as archive:
                    self.assertEqual(archive.read(name), b"payload")


class StandaloneHostCapabilityContract(unittest.TestCase):
    """The accepted capability sets, checked against the build that emits them."""

    def test_python_sets_match_the_cmake_declaration(self) -> None:
        base, optional, contract = cmake_standalone_capability_declaration()
        self.assertEqual(
            sorted(rac.CONTROL_STANDALONE_HOST_BASE_CAPABILITIES), sorted(base)
        )
        self.assertEqual(
            sorted(rac.CONTROL_STANDALONE_HOST_GPU_CAPABILITIES), sorted(optional)
        )
        self.assertEqual(
            sorted(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES), sorted(contract)
        )

    def test_accepted_sets_are_exactly_base_and_base_plus_each_composition(self) -> None:
        base = tuple(sorted(rac.CONTROL_STANDALONE_HOST_BASE_CAPABILITIES))
        full = tuple(
            sorted(
                rac.CONTROL_STANDALONE_HOST_BASE_CAPABILITIES
                + rac.CONTROL_STANDALONE_HOST_GPU_CAPABILITIES
            )
        )
        contract = tuple(
            sorted(
                rac.CONTROL_STANDALONE_HOST_BASE_CAPABILITIES
                + rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES
            )
        )
        self.assertEqual(rac.CONTROL_STANDALONE_HOST_CAPABILITY_SETS, (base, full, contract))

    def test_accepted_sets_are_sorted_and_unique(self) -> None:
        # The host emits them sorted, so a mismatch reads as a missing or extra
        # entry rather than as a reordering.
        for entry in rac.CONTROL_STANDALONE_HOST_CAPABILITY_SETS:
            self.assertEqual(list(entry), sorted(entry))
            self.assertEqual(len(entry), len(set(entry)))

    def test_the_parser_finds_a_real_declaration(self) -> None:
        # Control: the parser above returns nothing when pointed at the wrong
        # text, so a passing drift test cannot be an empty comparison.
        base, optional, contract = cmake_standalone_capability_declaration()
        self.assertTrue(base)
        self.assertTrue(optional)
        self.assertTrue(contract)
        self.assertNotEqual(base, optional)
        self.assertNotEqual(optional, contract)


class StandaloneHostCapabilityConfigurations(unittest.TestCase):
    """Both shipping configurations, verified through the production path."""

    def test_gpu_enabled_artifact_verifies(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(Path(td), STANDALONE_GPU_CAPABILITIES)
            rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_contract_composition_artifact_verifies_where_the_ui_comes_from_vellum(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(
                Path(td),
                sorted(
                    STANDALONE_BASE_CAPABILITIES
                    + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
                ),
                ui_from_vellum=True,
            )
            rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_contract_composition_is_refused_where_pulp_provides_the_ui(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(
                Path(td),
                sorted(
                    STANDALONE_BASE_CAPABILITIES
                    + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
                ),
            )
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_full_composition_is_refused_where_the_ui_comes_from_vellum(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(
                Path(td), STANDALONE_GPU_CAPABILITIES, ui_from_vellum=True)
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_minimal_composition_verifies_either_way(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            for ui_from_vellum in (True, False):
                path = standalone_capability_archive(
                    Path(td), STANDALONE_BASE_CAPABILITIES, ui_from_vellum)
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_negative_control_rejects_contract_and_gpu_together(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(
                Path(td),
                sorted(
                    STANDALONE_GPU_CAPABILITIES
                    + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
                ),
            )
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_gpu_disabled_artifact_verifies(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(Path(td), STANDALONE_BASE_CAPABILITIES)
            rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_negative_control_rejects_an_unknown_capability(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(
                Path(td),
                sorted(STANDALONE_GPU_CAPABILITIES + ["dev.pulp.disk/write@1"]),
            )
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_negative_control_rejects_a_missing_base_capability(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(
                Path(td), ["dev.pulp.gpu/health.read@1", "dev.pulp.instance/read@1"]
            )
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_negative_control_rejects_unsorted_capabilities(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = standalone_capability_archive(
                Path(td), list(reversed(STANDALONE_GPU_CAPABILITIES))
            )
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)


def ui_config_archive(root: Path, config: str | None) -> Path:
    """An SDK archive whose PulpConfig.cmake holds ``config`` (none when None)."""
    path = root / "sdk.tar.gz"
    with tarfile.open(path, "w:gz") as tar:
        members = {"pulp-sdk/README.md": b"sdk\n"}
        if config is not None:
            members[rac.SDK_PULP_CONFIG_MEMBER] = config.encode()
        for name, data in members.items():
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return path


class SdkUiSourceDetection(unittest.TestCase):
    """The SDK's PulpConfig.cmake decides which composition its host may hold."""


    def test_an_override_or_ambiguous_assignment_is_refused(self) -> None:
        refused = [
            'set(PULP_SDK_UI_FROM_VELLUM "ON")\nset(PULP_SDK_UI_FROM_VELLUM "OFF")\n',
            'set(PULP_SDK_UI_FROM_VELLUM "ON")\nunset(PULP_SDK_UI_FROM_VELLUM)\n',
            'set(PULP_SDK_UI_FROM_VELLUM ON)\n',
            'set(PULP_SDK_UI_FROM_VELLUM "ON" CACHE BOOL "")\n',
            'set(PULP_SDK_UI_FROM_VELLUM "maybe")\n',
            'set(PULP_SDK_UI_FROM_VELLUM "")\n',
        ]
        for config in refused:
            with self.subTest(config=config), tempfile.TemporaryDirectory() as td:
                with rac.Archive(ui_config_archive(Path(td), config)) as archive:
                    with self.assertRaises(rac.ContentError):
                        rac.sdk_ui_from_vellum(archive)

    def test_the_installed_template_has_exactly_one_assignment(self) -> None:
        # Control: the strict reader accepts what the build installs.
        template = (ROOT / "tools/cmake/PulpConfig.cmake.in").read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as td:
            config = template.replace("@PULP_SDK_UI_FROM_VELLUM@", "ON")
            with rac.Archive(ui_config_archive(Path(td), config)) as archive:
                self.assertTrue(rac.sdk_ui_from_vellum(archive))

    def test_reads_the_configured_value(self) -> None:
        cases = {
            'set(PULP_SDK_UI_FROM_VELLUM "ON")\n': True,
            'set(PULP_SDK_UI_FROM_VELLUM "OFF")\n': False,
            # An SDK from before the flag: it only reads it, or names it nowhere.
            'if(PULP_SDK_UI_FROM_VELLUM)\nendif()\n': False,
            "include(Other)\n": False,
            # A commented-out assignment is not code; CMake ignores it too.
            '# set(PULP_SDK_UI_FROM_VELLUM "ON")\nset(PULP_SDK_UI_FROM_VELLUM "OFF")\n': False,
            None: False,
        }
        for config, expected in cases.items():
            with self.subTest(config=config), tempfile.TemporaryDirectory() as td:
                with rac.Archive(ui_config_archive(Path(td), config)) as archive:
                    self.assertIs(rac.sdk_ui_from_vellum(archive), expected)

    def _platform(
        self,
        root: Path,
        cli_capabilities: list[str],
        ui_from_vellum: str,
        cli_ui_from_vellum: bool | None,
        matrix: "rac.ProductMatrix" = RULE_MATRIX,
        *,
        sdk_extras: dict[str, bytes] | None = None,
        sdk_modes: dict[str, int] | None = None,
    ) -> None:
        """A darwin-arm64 release: an SDK in `ui_from_vellum`'s mode, and a CLI
        whose host declares `cli_capabilities` and that records
        `cli_ui_from_vellum` as its own build's mode (None: no record)."""
        platform = "darwin-arm64"
        sdk_extras = sdk_extras or {}
        cli = set(rac.cli_members(platform, matrix, VERSION))
        if cli_ui_from_vellum is None:
            cli.discard(rac.CLI_UI_MODE_MEMBER)
        else:
            cli.add(rac.CLI_UI_MODE_MEMBER)
        write_archive(
            root / rac.cli_asset_name(platform),
            cli,
            as_zip=False,
            platform=platform,
            payload_overrides={
                rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST: standalone_manifest_payload(cli_capabilities),
                rac.CONTROL_STANDALONE_HOST_CLI_MEMBER: standalone_host_payload(cli_capabilities),
                rac.CLI_UI_MODE_MEMBER: cli_ui_mode_payload(bool(cli_ui_from_vellum)),
            },
        )
        contract = sorted(
            STANDALONE_BASE_CAPABILITIES + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
        )
        sdk_capabilities = contract if ui_from_vellum == "ON" else STANDALONE_GPU_CAPABILITIES
        write_archive(
            root / rac.sdk_asset_name(platform),
            set(rac.required_sdk_members(
                platform, matrix, VERSION, ui_from_vellum == "ON")) | set(sdk_extras),
            as_zip=False,
            platform=platform,
            mode_overrides=sdk_modes,
            payload_overrides={
                **(vellum_mode_sdk_overrides(platform) if ui_from_vellum == "ON" else {}),
                rac.CONTROL_STANDALONE_HOST_SDK_MANIFEST: standalone_manifest_payload(sdk_capabilities),
                rac.CONTROL_STANDALONE_HOST_SDK_MEMBER: standalone_host_payload(sdk_capabilities),
                rac.SDK_PULP_CONFIG_MEMBER: (
                    f'set(PULP_SDK_UI_FROM_VELLUM "{ui_from_vellum}")\n'.encode()
                ),
                **sdk_extras,
            },
        )

    def verify(
        self, root: Path, matrix: "rac.ProductMatrix" = RULE_MATRIX,
        *, native_signatures: bool = False,
    ) -> None:
        rac.verify_platform(
            root, "darwin-arm64", VERSION, SOURCE_SHA,
            native_signatures=native_signatures, matrix=matrix,
        )

    # A release below cli_ui_mode_floor: its CLI archive carries no record of
    # its own mode.
    NO_RECORD_MATRIX = replace(RULE_MATRIX, cli_ui_mode_floor="999999.0.0")

    def test_below_the_floor_a_pulp_ui_cli_beside_a_vellum_sdk_verifies(self) -> None:
        # release-cli builds the CLI without the Vellum UI mode, so its host
        # declares GPU health even where the SDK serves its UI from Vellum.
        self.assertFalse(rac.cli_ui_mode_required("darwin-arm64", self.NO_RECORD_MATRIX, VERSION))
        with tempfile.TemporaryDirectory() as td:
            self._platform(Path(td), STANDALONE_GPU_CAPABILITIES, "ON", None, self.NO_RECORD_MATRIX)
            self.verify(Path(td), self.NO_RECORD_MATRIX)

    def test_a_below_floor_backfill_retains_the_legacy_host_rule(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            self._platform(
                Path(td), STANDALONE_GPU_CAPABILITIES, "ON", True, self.NO_RECORD_MATRIX
            )
            self.verify(Path(td), self.NO_RECORD_MATRIX)

    def test_above_the_floor_a_vellum_record_refuses_the_gpu_set(self) -> None:
        # The CLI's own record rules above the floor: one that says Vellum may
        # not declare GPU health, even beside an SDK with Pulp's own UI.
        with tempfile.TemporaryDirectory() as td:
            self._platform(Path(td), STANDALONE_GPU_CAPABILITIES, "OFF", True)
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                self.verify(Path(td))
        # Control: the same host with a Pulp-UI record verifies.
        with tempfile.TemporaryDirectory() as td:
            self._platform(Path(td), STANDALONE_GPU_CAPABILITIES, "OFF", False)
            self.verify(Path(td))

    def test_below_the_floor_the_sdk_mode_does_not_license_a_contract_cli(self) -> None:
        contract = sorted(
            STANDALONE_BASE_CAPABILITIES + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
        )
        with tempfile.TemporaryDirectory() as td:
            self._platform(Path(td), contract, "ON", None, self.NO_RECORD_MATRIX)
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                self.verify(Path(td), self.NO_RECORD_MATRIX)

    def test_vellum_mode_sdk_beside_a_pulp_ui_cli_verifies(self) -> None:
        # The release ships both: the SDK built in the Vellum UI mode, the CLI
        # built with Pulp's own UI and a host that declares GPU health.
        with tempfile.TemporaryDirectory() as td:
            self._platform(Path(td), STANDALONE_GPU_CAPABILITIES, "ON", False)
            self.verify(Path(td))

    def test_native_signatures_refuse_unsigned_sdk_importer_when_required(self) -> None:
        importer = "pulp-sdk/bin/pulp-import-design"

        def codesign(args, **_kwargs):
            if args[-1].endswith("/" + importer):
                return subprocess.CompletedProcess(args, 1, "", "importer unsigned")
            return subprocess.CompletedProcess(args, 0, "", "")

        with tempfile.TemporaryDirectory() as td, mock.patch.object(
            rac.sys, "platform", "darwin"
        ), mock.patch.object(rac.subprocess, "run", side_effect=codesign):
            root = Path(td)
            self._platform(root, STANDALONE_GPU_CAPABILITIES, "OFF", False)
            with self.assertRaisesRegex(
                rac.ContentError, f"{importer}: invalid or missing code signature: importer unsigned"
            ):
                self.verify(root, native_signatures=True)

            self._platform(root, STANDALONE_GPU_CAPABILITIES, "ON", False)
            self.verify(root, native_signatures=True)

            pre_handoff = replace(RULE_MATRIX, capability_handoff_floor="999999.0.0")
            self._platform(root, STANDALONE_GPU_CAPABILITIES, "OFF", False, pre_handoff)
            self.verify(root, pre_handoff, native_signatures=True)

    def test_native_signatures_cover_optional_sdk_importer(self) -> None:
        importer = "pulp-sdk/bin/pulp-import-design"
        matrix = replace(RULE_MATRIX, capability_handoff_floor="999999.0.0")
        payload = member_payload(importer, "darwin-arm64")
        checked = []
        unsigned = False

        def codesign(args, **_kwargs):
            self.assertEqual(args[:-1], ["codesign", "--verify", "--strict", "--verbose=2"])
            if args[-1].endswith("/" + importer):
                self.assertEqual(Path(args[-1]).read_bytes(), payload)
                checked.append(importer)
                if unsigned:
                    return subprocess.CompletedProcess(args, 1, "", "optional importer unsigned")
            return subprocess.CompletedProcess(args, 0, "", "")

        with tempfile.TemporaryDirectory() as td, mock.patch.object(
            rac.sys, "platform", "darwin"
        ), mock.patch.object(rac.subprocess, "run", side_effect=codesign):
            root = Path(td)
            for ui_mode in ("OFF", "ON"):
                self.assertNotIn(importer, rac.required_sdk_members("darwin-arm64", matrix, VERSION, ui_mode == "ON"))
                self._platform(root, STANDALONE_GPU_CAPABILITIES, ui_mode, False, matrix)
                self.verify(root, matrix, native_signatures=True)
            self.assertEqual(checked, [])

            self._platform(root, STANDALONE_GPU_CAPABILITIES, "OFF", False, matrix,
                           sdk_extras={importer: payload})
            self.verify(root, matrix, native_signatures=True)
            unsigned = True
            with self.assertRaisesRegex(rac.ContentError, f"{importer}: invalid or missing code signature: optional importer unsigned"):
                self.verify(root, matrix, native_signatures=True)
            self.assertEqual(checked, [importer, importer])
            self._platform(root, STANDALONE_GPU_CAPABILITIES, "OFF", False, matrix,
                           sdk_extras={importer: payload}, sdk_modes={importer: 0o644})
            with self.assertRaisesRegex(rac.ContentError, "non-executable shipped binary"):
                self.verify(root, matrix)

    @staticmethod
    def _universal_payload(slices, endian, wide):
        # Synthetic fat headers for routing tests; codesign is controlled below.
        record = endian + ("IIQQII" if wide else "IIIII")
        offset = 8 + len(slices) * struct.calcsize(record)
        table = bytearray(struct.pack(endian + "II", 0xCAFEBABF if wide else 0xCAFEBABE, len(slices)))
        for index, payload in enumerate(slices):
            fields = (index + 1, 0, offset, len(payload), 0)
            table.extend(struct.pack(record, *fields, *([0] if wide else [])))
            offset += len(payload)
        return bytes(table) + b"".join(slices)

    def test_native_signatures_cover_additional_sdk_native_payloads(self) -> None:
        matrix = replace(RULE_MATRIX, capability_handoff_floor="999999.0.0")
        cases = [("pulp-sdk/lib/libyogacore.dylib", b"dylib fixture")]
        for endian in (">", "<"):
            for wide in (False, True):
                native = struct.pack(endian + "7I", 0xFEEDFACF if wide else 0xFEEDFACE, 0, 0, 2, 0, 0, 0)
                if wide:
                    native += bytes(4)
                # Neither a native-looking name nor an executable mode is needed.
                cases.append(("pulp-sdk/share/optional.dat", native))
                cases.append(("pulp-sdk/lib/libfastgltf.a", self._universal_payload([b"!<arch>\n", native], endian, wide)))
        # Incomplete fat records must reach codesign, never the static exception.
        for payload in (
            bytes.fromhex("cafebabe"),
            struct.pack(">II", 0xCAFEBABE, 0),
            struct.pack(">II", 0xCAFEBABE, 65),
            struct.pack(">II", 0xCAFEBABE, 1),
            struct.pack(">7I", 0xCAFEBABE, 1, 1, 0, 0, 8, 0),
            struct.pack(">7I", 0xCAFEBABE, 1, 1, 0, 28, 1, 0) + b"!<arch>\n",
            struct.pack(">7I", 0xCAFEBABE, 1, 1, 0, 4096, 8, 0),
        ):
            cases.append(("pulp-sdk/share/optional.dat", payload))
        for member, payload in cases:
            with self.subTest(member=member, payload=payload.hex()), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                self._platform(root, STANDALONE_GPU_CAPABILITIES, "OFF", False, matrix,
                               sdk_extras={member: payload})
                checked = []
                unsigned = False

                def codesign(args, **_kwargs):
                    self.assertEqual(args[:-1], ["codesign", "--verify", "--strict", "--verbose=2"])
                    if args[-1].endswith("/" + member):
                        self.assertEqual(Path(args[-1]).read_bytes(), payload)
                        checked.append(member)
                        if unsigned:
                            return subprocess.CompletedProcess(args, 1, "", "optional native payload unsigned")
                    return subprocess.CompletedProcess(args, 0, "", "")

                with mock.patch.object(rac.sys, "platform", "darwin"), mock.patch.object(
                    rac.subprocess, "run", side_effect=codesign,
                ):
                    self.verify(root, matrix, native_signatures=True)
                    unsigned = True
                    with self.assertRaisesRegex(rac.ContentError, "invalid or missing code signature: optional native payload unsigned"):
                        self.verify(root, matrix, native_signatures=True)
                    self.assertEqual(checked, [member, member])

    def test_native_signatures_allow_sdk_scripts_and_static_archives(self) -> None:
        matrix = replace(RULE_MATRIX, capability_handoff_floor="999999.0.0")
        extras = {
            "pulp-sdk/bin/optional.sh": b"#!/bin/sh\nexit 0\n",
            "pulp-sdk/lib/libfastgltf.a": b"!<arch>\n",
        }
        for endian, wide, stem in ((">", False, "yogacore"), (">", True, "hwy"),
                                   ("<", False, "yaml-cpp"), ("<", True, "SheenBidi")):
            extras[f"pulp-sdk/lib/lib{stem}.a"] = self._universal_payload(
                [b"!<arch>\n", b"!<arch>\n"], endian, wide,
            )

        def codesign(args, **_kwargs):
            self.assertFalse(any(args[-1].endswith("/" + member) for member in extras))
            return subprocess.CompletedProcess(args, 0, "", "")

        with tempfile.TemporaryDirectory() as td, mock.patch.object(rac.sys, "platform", "darwin"), mock.patch.object(
            rac.subprocess, "run", side_effect=codesign,
        ):
            root = Path(td)
            self._platform(root, STANDALONE_GPU_CAPABILITIES, "OFF", False, matrix, sdk_extras=extras)
            self.verify(root, matrix, native_signatures=True)

    def test_cli_host_is_judged_by_the_cli_record_not_the_sdk(self) -> None:
        contract = sorted(
            STANDALONE_BASE_CAPABILITIES + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
        )
        with tempfile.TemporaryDirectory() as td:
            self._platform(Path(td), contract, "OFF", True)
            self.verify(Path(td))
        # Control: the same contract host recorded as a Pulp-UI build is
        # refused, so the pass above came from the CLI's own record.
        with tempfile.TemporaryDirectory() as td:
            self._platform(Path(td), contract, "ON", False)
            with self.assertRaisesRegex(rac.ContentError, "capabilities"):
                self.verify(Path(td))

    def test_cli_without_a_recorded_mode_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            self._platform(Path(td), STANDALONE_GPU_CAPABILITIES, "ON", None)
            with self.assertRaisesRegex(rac.ContentError, rac.CLI_UI_MODE_MEMBER):
                self.verify(Path(td))

    def _cli_with_mode_record(self, root: Path, record: bytes) -> Path:
        """A Pulp-UI CLI archive whose UI-mode record is replaced by ``record``."""
        path = standalone_capability_archive(root, STANDALONE_GPU_CAPABILITIES)
        with tarfile.open(path, "r:gz") as source:
            members = [(m, source.extractfile(m).read() if m.isfile() else None)
                       for m in source.getmembers()]
        with tarfile.open(path, "w:gz") as target:
            for info, data in members:
                if info.name == rac.CLI_UI_MODE_MEMBER:
                    data = record
                    info.size = len(data)
                target.addfile(info, io.BytesIO(data) if data is not None else None)
        return path

    def test_malformed_cli_mode_record_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = self._cli_with_mode_record(
                Path(td), b'{"schema": "pulp.cli-ui-mode.v1", "ui_from_vellum": "OFF"}\n')
            with self.assertRaisesRegex(rac.ContentError, "must be"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_cli_mode_record_with_a_repeated_key_is_refused(self) -> None:
        # json.loads keeps the last value, so a repeated key would quietly decide
        # the mode the Standalone host is judged by.
        record = (b'{"schema": "pulp.cli-ui-mode.v1", "ui_from_vellum": false, '
                  b'"ui_from_vellum": true}\n')
        with tempfile.TemporaryDirectory() as td:
            path = self._cli_with_mode_record(Path(td), record)
            with self.assertRaisesRegex(rac.ContentError, "duplicate key 'ui_from_vellum'"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)
        # Control: the same record with the key once verifies.
        with tempfile.TemporaryDirectory() as td:
            path = self._cli_with_mode_record(
                Path(td), b'{"schema": "pulp.cli-ui-mode.v1", "ui_from_vellum": false}\n')
            rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_the_installed_config_template_sets_the_flag_the_reader_parses(self) -> None:
        # Control: the reader is only meaningful if the template writes the
        # line in the form it looks for.
        template = (ROOT / "tools/cmake/PulpConfig.cmake.in").read_text(encoding="utf-8")
        self.assertIn('set(PULP_SDK_UI_FROM_VELLUM "@PULP_SDK_UI_FROM_VELLUM@")', template)


class VellumModeSdkArchive(unittest.TestCase):
    """An SDK whose UI comes from Vellum drops Pulp's UI and importer, not the handoff."""

    PLATFORM = "darwin-arm64"

    def members(self) -> set[str]:
        return set(rac.required_sdk_members(self.PLATFORM, RULE_MATRIX, VERSION, True))

    def mode_host(self) -> dict[str, bytes]:
        # The Standalone host of an SDK whose UI comes from Vellum declares no
        # GPU capability.
        capabilities = sorted(
            STANDALONE_BASE_CAPABILITIES + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
        )
        return {
            rac.CONTROL_STANDALONE_HOST_SDK_MANIFEST: standalone_manifest_payload(capabilities),
            rac.CONTROL_STANDALONE_HOST_SDK_MEMBER: standalone_host_payload(capabilities),
        }

    def verify(self, members: set[str], overrides: dict[str, bytes] | None = None) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / rac.sdk_asset_name(self.PLATFORM)
            write_archive(
                path, members, as_zip=False, platform=self.PLATFORM,
                payload_overrides={**vellum_mode_sdk_overrides(self.PLATFORM),
                                   **self.mode_host(), **(overrides or {})},
            )
            rac.verify_sdk_archive(path, self.PLATFORM, VERSION, SOURCE_SHA, matrix=RULE_MATRIX)

    def test_mode_sdk_without_pulp_ui_or_importer_passes(self) -> None:
        members = self.members()
        self.assertFalse(any("libpulp-view" in name for name in members))
        self.assertNotIn("pulp-sdk/bin/pulp-import-design", members)
        self.assertIn("pulp-sdk/share/pulp/agent-capability-handoff.json", members)
        self.verify(members)

    def test_default_contract_still_requires_pulp_ui_and_importer(self) -> None:
        # Control: the dropped members are the mode's, not the matrix's.
        members = set(rac.required_sdk_members(self.PLATFORM, RULE_MATRIX, VERSION))
        self.assertIn("pulp-sdk/lib/libpulp-view-core.a", members)
        self.assertIn("pulp-sdk/bin/pulp-import-design", members)

    def test_mode_sdk_shipping_a_pulp_ui_archive_is_rejected(self) -> None:
        with self.assertRaisesRegex(rac.ContentError, "must not ship Pulp's own UI archives"):
            self.verify(self.members() | {"pulp-sdk/lib/libpulp-view-core.a"})

    def test_mode_sdk_shipping_the_importer_is_rejected(self) -> None:
        for extra in ("pulp-sdk/bin/pulp-import-design",
                      "pulp-sdk/bin/browser_capture-v1/capture.mjs"):
            with self.subTest(extra=extra):
                with self.assertRaisesRegex(rac.ContentError, "belongs to Vellum's importer"):
                    self.verify(self.members() | {extra})

    def test_mode_sdk_still_requires_the_capability_handoff(self) -> None:
        members = self.members() - {"pulp-sdk/share/pulp/agent-capability-handoff.json"}
        with self.assertRaisesRegex(rac.ContentError, "agent-capability-handoff.json"):
            self.verify(members)

    def test_mode_sdk_handoff_must_record_the_mode(self) -> None:
        handoff = member_payload("pulp-sdk/share/pulp/agent-capability-handoff.json", self.PLATFORM)
        with self.assertRaisesRegex(rac.ContentError, "records ui_from_vellum false"):
            self.verify(self.members(),
                        {"pulp-sdk/share/pulp/agent-capability-handoff.json": handoff})

    def test_mode_sdk_marker_must_record_the_mode(self) -> None:
        marker = member_payload("pulp-sdk/sdk-provenance.json", self.PLATFORM)
        with self.assertRaisesRegex(rac.ContentError, "ui_from_vellum"):
            self.verify(self.members(), {"pulp-sdk/sdk-provenance.json": marker})

    def test_default_sdk_marker_claiming_vellum_is_rejected(self) -> None:
        marker = json.loads(member_payload("pulp-sdk/sdk-provenance.json", self.PLATFORM))
        marker["ui_from_vellum"] = True
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / rac.sdk_asset_name(self.PLATFORM)
            write_archive(
                path,
                set(rac.required_sdk_members(self.PLATFORM, RULE_MATRIX, VERSION)),
                as_zip=False, platform=self.PLATFORM,
                payload_overrides={"pulp-sdk/sdk-provenance.json": json.dumps(marker).encode()},
            )
            with self.assertRaisesRegex(rac.ContentError, "ui_from_vellum"):
                rac.verify_sdk_archive(path, self.PLATFORM, VERSION, SOURCE_SHA, matrix=RULE_MATRIX)

    def test_fixture_drops_known_pulp_ui_stems(self) -> None:
        # Control: the rule's tests exercise real library stems, including
        # the one the rejection test adds back.
        self.assertIn("pulp-view-core", RULE_MATRIX.ui_from_vellum_absent_library_stems)
        self.assertLessEqual(set(RULE_MATRIX.ui_from_vellum_absent_library_stems), _KNOWN_STEMS)

    def test_production_absent_stems_are_known_library_stems(self) -> None:
        self.assertLessEqual(
            set(rac.DEFAULT_MATRIX.ui_from_vellum_absent_library_stems), _KNOWN_STEMS
        )

    def test_a_matrix_without_the_mode_data_leaves_the_rule_inert(self) -> None:
        doc = json.loads(rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
        doc.pop("cli_ui_mode_floor", None)
        doc.pop("ui_from_vellum_absent_library_stems", None)
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "matrix.json"
            path.write_text(json.dumps(doc), encoding="utf-8")
            matrix = rac.ProductMatrix.load(path)
        self.assertEqual(matrix.ui_from_vellum_absent_library_stems, frozenset())
        self.assertFalse(rac.cli_ui_mode_required(self.PLATFORM, matrix, VERSION))
        self.assertEqual(
            rac.expected_pulp_libraries(self.PLATFORM, matrix, True),
            rac.expected_pulp_libraries(self.PLATFORM, matrix, False),
        )


class ProductionVellumModeSdk(unittest.TestCase):
    """The production matrix carries the Vellum-mode data: the Pulp UI archives
    an SDK whose UI comes from Vellum does not build. Without it every such SDK
    is refused for lacking them."""

    PLATFORM = "darwin-arm64"
    # The libraries PULP_UI_FROM_VELLUM_IN_TREE leaves out of the SDK.
    STEMS = {
        "pulp-bundled-fonts", "pulp-bundled-noto-color-emoji", "pulp-canvas", "pulp-design-import",
        "pulp-design-import-audio-pack", "pulp-render", "pulp-standalone",
        "pulp-standalone-native", "pulp-view", "pulp-view-audio", "pulp-view-core",
        "pulp-view-graph-editor", "pulp-view-native", "pulp-view-platform",
        "pulp-view-script", "pulp-view-tooling", "pulp-view-webview",
        "pulp-view-webview-backend",
    }

    def members(self) -> set[str]:
        return set(rac.required_sdk_members(self.PLATFORM, rac.DEFAULT_MATRIX, VERSION, True))

    def verify(self, members: set[str]) -> None:
        capabilities = sorted(
            STANDALONE_BASE_CAPABILITIES + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
        )
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / rac.sdk_asset_name(self.PLATFORM)
            write_archive(
                path, members, as_zip=False, platform=self.PLATFORM,
                payload_overrides={
                    **vellum_mode_sdk_overrides(self.PLATFORM),
                    rac.CONTROL_STANDALONE_HOST_SDK_MANIFEST: standalone_manifest_payload(capabilities),
                    rac.CONTROL_STANDALONE_HOST_SDK_MEMBER: standalone_host_payload(capabilities),
                },
            )
            rac.verify_sdk_archive(path, self.PLATFORM, VERSION, SOURCE_SHA)

    def test_production_matrix_lists_the_vellum_mode_absent_stems(self) -> None:
        self.assertEqual(set(rac.DEFAULT_MATRIX.ui_from_vellum_absent_library_stems), self.STEMS)

    def test_a_vellum_mode_sdk_without_exactly_those_archives_verifies(self) -> None:
        members = self.members()
        for stem in self.STEMS:
            self.assertNotIn(rac.sdk_library_member(stem, self.PLATFORM), members)
        self.verify(members)

    def test_a_vellum_mode_sdk_missing_another_library_still_fails(self) -> None:
        # Control: only the UI archives are excused.
        members = self.members()
        dropped = "pulp-sdk/lib/libpulp-format.a"
        self.assertIn(dropped, members)
        with self.assertRaisesRegex(rac.ContentError, "missing SDK product.*libpulp-format"):
            self.verify(members - {dropped})

    def test_linux_requires_bridge_archives_only_for_vellum_mode(self) -> None:
        bridges = {f"pulp-sdk/lib/libpulp-vellum{suffix}.a"
                   for suffix in ("", "-audio", "-components", "-scripted")}
        for platform in ("linux-x64", "linux-arm64"):
            with self.subTest(platform=platform), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                _, legacy_members = make_platform(root, platform)
                self.assertTrue(bridges.isdisjoint(legacy_members))
                rac.verify_cli_archive(root / rac.cli_asset_name(platform), platform, VERSION)
                archive = root / rac.sdk_asset_name(platform)
                rac.verify_sdk_archive(archive, platform, VERSION, SOURCE_SHA)

                members = set(rac.required_sdk_members(platform, rac.DEFAULT_MATRIX, VERSION, True))
                self.assertTrue(bridges <= members)
                self.assertNotIn("pulp-sdk/lib/libpulp-bundled-noto-color-emoji.a", members)
                mode = vellum_mode_sdk_overrides(platform)
                write_archive(archive, members, as_zip=False, platform=platform, payload_overrides=mode)
                rac.verify_sdk_archive(archive, platform, VERSION, SOURCE_SHA)

                dropped = "pulp-sdk/lib/libpulp-vellum-scripted.a"
                write_archive(archive, members - {dropped}, as_zip=False, platform=platform,
                              payload_overrides=mode)
                with self.assertRaisesRegex(rac.ContentError, "missing SDK product.*libpulp-vellum-scripted"):
                    rac.verify_sdk_archive(archive, platform, VERSION, SOURCE_SHA)

                old_doc = json.loads(rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8"))
                del old_doc["ui_from_vellum_platform_library_stems"]
                old_doc["ui_from_vellum_absent_library_stems"].remove("pulp-bundled-noto-color-emoji")
                old_path = root / "old-matrix.json"
                old_path.write_text(json.dumps(old_doc), encoding="utf-8")
                old = rac.ProductMatrix.load(old_path)
                write_archive(archive, legacy_members, as_zip=False, platform=platform)
                rac.verify_sdk_archive(archive, platform, VERSION, SOURCE_SHA, old)


class StandaloneHostCapabilityMarkers(unittest.TestCase):
    """The host must carry the broker's marker for every capability it declares."""

    CONTRACT = sorted(
        STANDALONE_BASE_CAPABILITIES + list(rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES)
    )

    def _cli(self, root: Path, capabilities: list[str], omit: tuple[str, ...] = (),
             ui_from_vellum: bool = False) -> Path:
        path = root / rac.cli_asset_name("darwin-arm64")
        write_archive(
            path,
            set(rac.cli_members("darwin-arm64", RULE_MATRIX, VERSION)),
            as_zip=False,
            platform="darwin-arm64",
            payload_overrides={
                rac.CONTROL_STANDALONE_HOST_CLI_MANIFEST: standalone_manifest_payload(capabilities),
                rac.CONTROL_STANDALONE_HOST_CLI_MEMBER: standalone_host_payload(capabilities, omit),
                rac.CLI_UI_MODE_MEMBER: cli_ui_mode_payload(ui_from_vellum),
            },
        )
        return path

    def test_marker_table_matches_the_broker_derivation(self) -> None:
        derived = broker_capability_markers()
        for capability, marker in rac.CONTROL_STANDALONE_HOST_CAPABILITY_MARKERS.items():
            self.assertEqual(derived[capability], marker, capability)
        for entry in rac.CONTROL_STANDALONE_HOST_CAPABILITY_SETS:
            for capability in entry:
                self.assertIn(capability, rac.CONTROL_STANDALONE_HOST_CAPABILITY_MARKERS)

    def test_contract_host_carrying_every_marker_verifies(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = self._cli(Path(td), self.CONTRACT, ui_from_vellum=True)
            rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_contract_declared_without_its_markers_is_refused(self) -> None:
        for missing in rac.CONTROL_STANDALONE_HOST_CONTRACT_CAPABILITIES:
            with self.subTest(missing=missing), tempfile.TemporaryDirectory() as td:
                path = self._cli(Path(td), self.CONTRACT, omit=(missing,), ui_from_vellum=True)
                with self.assertRaisesRegex(rac.ContentError, "missing markers"):
                    rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_gpu_declared_without_its_marker_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = self._cli(
                Path(td), STANDALONE_GPU_CAPABILITIES, omit=("dev.pulp.gpu/health.read@1",)
            )
            with self.assertRaisesRegex(rac.ContentError, "missing markers"):
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)


class UiModeParity(unittest.TestCase):
    """The release verifier and the staged-SDK gate read the UI mode alike."""

    CONFIGS = [
        'set(PULP_SDK_UI_FROM_VELLUM "ON")\n',
        'set(PULP_SDK_UI_FROM_VELLUM "OFF")\nif(PULP_SDK_UI_FROM_VELLUM)\nendif()\n',
        'set(PULP_SDK_UI_FROM_VELLUM "ON")\nset(PULP_SDK_UI_FROM_VELLUM "OFF")\n',
        'set(PULP_SDK_UI_FROM_VELLUM "ON")\nunset(PULP_SDK_UI_FROM_VELLUM)\n',
        'set(PULP_SDK_UI_FROM_VELLUM ON)\n',
        'set(PULP_SDK_UI_FROM_VELLUM "ON" CACHE BOOL "")\n',
        'set(PULP_SDK_UI_FROM_VELLUM "ON") set(PULP_SDK_UI_FROM_VELLUM "OFF")\n',
        'set(PULP_SDK_UI_FROM_VELLUM "maybe")\n',
        'set(PULP_SDK_UI_FROM_VELLUM "ON")\nmessage(STATUS "${PULP_SDK_UI_FROM_VELLUM}")\n',
        '# set(PULP_SDK_UI_FROM_VELLUM "OFF")\nset(PULP_SDK_UI_FROM_VELLUM "ON")\n',
        'set(PULP_SDK_UI_FROM_VELLUM "ON")\nset(_x\n  PULP_SDK_UI_FROM_VELLUM)\n',
    ]

    def test_both_readers_agree(self) -> None:
        import check_vellum_sdk_staging as staging

        for config in self.CONFIGS:
            with self.subTest(config=config), tempfile.TemporaryDirectory() as td:
                prefix = Path(td) / "prefix"
                (prefix / "lib/cmake/Pulp").mkdir(parents=True)
                (prefix / "lib/cmake/Pulp/PulpConfig.cmake").write_text(config, encoding="utf-8")
                staged, staged_error = staging.recorded_ui_mode(prefix)
                with rac.Archive(ui_config_archive(Path(td), config)) as archive:
                    try:
                        released = rac.sdk_ui_from_vellum(archive)
                        released_error = None
                    except rac.ContentError as error:
                        released, released_error = None, error
                self.assertEqual(staged_error is None, released_error is None,
                                 f"staged: {staged_error}; release: {released_error}")
                if staged_error is None:
                    self.assertEqual(staged, released)

    def test_another_installed_cmake_file_may_not_assign_the_mode(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "sdk.tar.gz"
            members = {
                rac.SDK_PULP_CONFIG_MEMBER: b'set(PULP_SDK_UI_FROM_VELLUM "OFF")\n',
                "pulp-sdk/lib/cmake/Pulp/PulpTargets.cmake": b'set(PULP_SDK_UI_FROM_VELLUM "ON")\n',
            }
            with tarfile.open(path, "w:gz") as tar:
                for name, data in members.items():
                    info = tarfile.TarInfo(name)
                    info.size = len(data)
                    tar.addfile(info, io.BytesIO(data))
            with rac.Archive(path) as archive:
                with self.assertRaisesRegex(rac.ContentError, "only PulpConfig.cmake may record it"):
                    rac.sdk_ui_from_vellum(archive)


class StandaloneHostCapabilityHistoricalFailures(unittest.TestCase):
    """Both hardcoded lists that shipped, replayed against both configurations.

    The releases cut at v0.829.1 and v0.830.0 verified against a list that
    omitted the GPU health probe, so every GPU-enabled darwin artifact failed
    verification after a full build. Adding the probe to that list
    unconditionally moved the failure instead of removing it: the same
    comparison then rejects a GPU-disabled artifact. Only a contract that admits
    both configurations resolves it, and these replays are what prove that.
    """

    PRE_FIX = ("dev.pulp.instance/read@1", "dev.pulp.state/read@1")
    INCOMPLETE_FIX = (
        "dev.pulp.gpu/health.read@1",
        "dev.pulp.instance/read@1",
        "dev.pulp.state/read@1",
    )

    def _replay(self, pinned: tuple[str, ...], capabilities: list[str]) -> None:
        with mock.patch.object(
            rac, "CONTROL_STANDALONE_HOST_CAPABILITY_SETS", (pinned,)
        ):
            with tempfile.TemporaryDirectory() as td:
                path = standalone_capability_archive(Path(td), capabilities)
                rac.verify_cli_archive(path, "darwin-arm64", VERSION, matrix=RULE_MATRIX)

    def test_pre_fix_list_rejected_the_gpu_enabled_artifact(self) -> None:
        with self.assertRaisesRegex(rac.ContentError, "capabilities"):
            self._replay(self.PRE_FIX, STANDALONE_GPU_CAPABILITIES)

    def test_incomplete_fix_rejects_the_gpu_disabled_artifact(self) -> None:
        with self.assertRaisesRegex(rac.ContentError, "capabilities"):
            self._replay(self.INCOMPLETE_FIX, STANDALONE_BASE_CAPABILITIES)

    def test_neither_shipped_list_accepted_both_configurations(self) -> None:
        for pinned in (self.PRE_FIX, self.INCOMPLETE_FIX):
            accepted = [
                capabilities
                for capabilities in (
                    STANDALONE_BASE_CAPABILITIES,
                    STANDALONE_GPU_CAPABILITIES,
                )
                if list(pinned) == capabilities
            ]
            self.assertEqual(len(accepted), 1, pinned)


class ActivePlatformsContract(unittest.TestCase):
    """The active_platforms shipping knob and its asset-contract derivation."""

    @staticmethod
    def _load(mutate) -> "rac.ProductMatrix":
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "matrix.json"
            document = json.loads(
                rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8")
            )
            mutate(document)
            path.write_text(json.dumps(document), encoding="utf-8")
            return rac.ProductMatrix.load(path)

    def test_absent_field_means_every_platform(self) -> None:
        matrix = self._load(lambda d: d.pop("active_platforms", None))
        self.assertEqual(matrix.active_platforms, matrix.platforms)

    def test_subset_round_trips(self) -> None:
        matrix = self._load(
            lambda d: d.update(active_platforms=["darwin-arm64"])
        )
        self.assertEqual(matrix.active_platforms, ("darwin-arm64",))

    def test_flip_back_to_full_restores_the_full_contract(self) -> None:
        subset = self._load(
            lambda d: d.update(active_platforms=["darwin-arm64"])
        )
        restored = self._load(lambda d: d.pop("active_platforms", None))
        self.assertEqual(
            rac.release_asset_names(subset),
            ("pulp-darwin-arm64.tar.gz", "pulp-sdk-darwin-arm64.tar.gz"),
        )
        self.assertEqual(len(rac.release_asset_names(restored)), 12)
        self.assertIn("pulp-windows-x64.zip", rac.release_asset_names(restored))
        self.assertIn(
            "pulp-sdk-linux-arm64.tar.gz", rac.release_asset_names(restored)
        )

    def test_empty_subset_is_rejected(self) -> None:
        with self.assertRaisesRegex(rac.ContentError, "active_platforms"):
            self._load(lambda d: d.update(active_platforms=[]))

    def test_unknown_platform_is_rejected(self) -> None:
        with self.assertRaisesRegex(rac.ContentError, "not in the platform"):
            self._load(lambda d: d.update(active_platforms=["freebsd-x64"]))

    def test_darwinless_subset_is_rejected(self) -> None:
        with self.assertRaisesRegex(rac.ContentError, "darwin"):
            self._load(lambda d: d.update(active_platforms=["linux-x64"]))

    def test_all_platforms_verification_walks_only_the_active_subset(
        self,
    ) -> None:
        # --all-platforms against an empty directory fails on the FIRST
        # missing archive; with an arm-only subset that first (and only)
        # platform demanded must be darwin-arm64, and no linux/windows
        # archive may be requested.
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "matrix.json"
            document = json.loads(
                rac.DEFAULT_MATRIX_PATH.read_text(encoding="utf-8")
            )
            document["active_platforms"] = ["darwin-arm64"]
            path.write_text(json.dumps(document), encoding="utf-8")
            empty = Path(td) / "assets"
            empty.mkdir()
            import contextlib
            import io

            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                rc = rac.main(
                    [
                        str(empty),
                        "--all-platforms",
                        "--version",
                        VERSION,
                        "--source-sha",
                        SOURCE_SHA,
                        "--matrix",
                        str(path),
                    ]
                )
            self.assertEqual(rc, 1)
            self.assertIn("pulp-darwin-arm64", stderr.getvalue())
            self.assertNotIn("linux", stderr.getvalue())
            self.assertNotIn("windows", stderr.getvalue())


class SdkRpathClosure(unittest.TestCase):
    @staticmethod
    def macho(*, rpath: str | None) -> bytes:
        def command(kind: int, value: str) -> bytes:
            raw = value.encode() + b"\0"
            size = (12 + len(raw) + 7) & ~7
            return struct.pack("<III", kind, size, 12) + raw + b"\0" * (size - 12 - len(raw))

        commands = [command(0xC, "@rpath/libvellum-skia-dawn-provider-test.dylib")]
        if rpath is not None:
            commands.insert(0, command(0x8000001C, rpath))
        body = b"".join(commands)
        return struct.pack("<IIIIIIII", 0xFEEDFACF, 0, 0, 2, len(commands), len(body), 0, 0) + body

    @staticmethod
    def archive(data: bytes, library: bool = True):
        members = {"pulp-sdk/bin/pulp-au-instrument-probe"}
        if library:
            members.add("pulp-sdk/share/pulp/vellum-sdk/1.324.0/sdk/lib/libvellum-skia-dawn-provider-test.dylib")
        return type(
            "ArchiveStub",
            (),
            {
                "members": members,
                "path": Path("sdk.tar.gz"),
                "read": lambda self, name, limit=None: data if name.startswith("pulp-sdk/bin/") else b"",
            },
        )()

    def test_rpath_inside_archive_passes(self) -> None:
        archive = self.archive(self.macho(rpath="@executable_path/../share/pulp/vellum-sdk/1.324.0/sdk/lib"))
        rac.require_sdk_rpath_closure(archive, "darwin-arm64")

    def test_missing_rpath_fails(self) -> None:
        archive = self.archive(self.macho(rpath=None))
        with self.assertRaisesRegex(rac.ContentError, "no rpath resolving"):
            rac.require_sdk_rpath_closure(archive, "darwin-arm64")

    def test_wrong_rpath_fails(self) -> None:
        archive = self.archive(self.macho(rpath="@executable_path/../lib"))
        with self.assertRaisesRegex(rac.ContentError, "no rpath resolving"):
            rac.require_sdk_rpath_closure(archive, "darwin-arm64")

    def test_non_macho_script_is_ignored(self) -> None:
        self.assertEqual(rac._macho_load_paths(b"#!/bin/sh\n"), [])

    def test_truncated_macho_is_refused(self) -> None:
        with self.assertRaisesRegex(rac.ContentError, "truncated Mach-O"):
            rac._macho_load_paths(struct.pack("<I", 0xFEEDFACF))


if __name__ == "__main__":
    unittest.main()
