#!/usr/bin/env python3
"""Validate the exact Skia/Dawn provider used by the GPU-audio proof."""

from __future__ import annotations

import argparse
from collections import Counter
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

import fetch_skia_for_release as skia_fetch


SCHEMA = "pulp.gpu-audio-provider-identity.v1"
SHA256_RE = re.compile(r"[0-9a-f]{64}")
SHA1_RE = re.compile(r"(?<![0-9a-f])(?:[0-9a-f]{64}|[0-9a-f]{40})(?![0-9a-f])")


class IdentityError(ValueError):
    pass


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_json(path: Path, label: str) -> dict[str, Any]:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        raise IdentityError(f"invalid_{label}") from error
    if not isinstance(value, dict):
        raise IdentityError(f"invalid_{label}")
    return value


def require_sha(value: Any, pattern: re.Pattern[str], reason: str) -> str:
    if not isinstance(value, str) or pattern.fullmatch(value) is None:
        raise IdentityError(reason)
    return value


def skia_contract(manifest: dict[str, Any], platform: str) -> tuple[str, str]:
    dependencies = manifest.get("dependencies")
    if not isinstance(dependencies, list):
        raise IdentityError("invalid_dependency_manifest")
    skia = next(
        (item for item in dependencies if isinstance(item, dict) and item.get("name") == "Skia"),
        None,
    )
    if skia is None:
        raise IdentityError("skia_dependency_missing")
    determinism = skia.get("determinism")
    if not isinstance(determinism, dict):
        raise IdentityError("skia_determinism_missing")
    expected_dawn = require_sha(
        determinism.get("built_dawn"), SHA1_RE, "invalid_expected_dawn_sha"
    )
    manifest_key = skia_fetch.MATRIX_TO_MANIFEST.get(platform)
    if manifest_key is None:
        raise IdentityError("unsupported_provider_platform")
    assets = determinism.get("release_assets")
    if not isinstance(assets, dict):
        raise IdentityError("skia_release_assets_missing")
    asset = assets.get(manifest_key)
    if not isinstance(asset, dict):
        raise IdentityError("provider_platform_asset_missing")
    expected_asset = require_sha(
        asset.get("sha256"), SHA256_RE, "invalid_expected_asset_sha256"
    )
    return expected_dawn, expected_asset


def parse_dawn_header(path: Path) -> str:
    try:
        text = path.read_text(encoding="utf-8")
    except (OSError, UnicodeError) as error:
        raise IdentityError("dawn_header_unreadable") from error
    match = re.search(r"kDawnVersion\s*=\s*\{(?P<body>[^}]*)\}", text, re.DOTALL)
    if match is None:
        raise IdentityError("dawn_header_version_missing")
    values = re.findall(r"0x([0-9a-fA-F]{2})", match.group("body"))
    if len(values) != 20:
        raise IdentityError("dawn_header_version_invalid")
    return "".join(values).lower()


def generation_files(generation: dict[str, Any]) -> dict[str, dict[str, Any]]:
    files = generation.get("files")
    if not isinstance(files, list):
        raise IdentityError("generation_files_missing")
    result: dict[str, dict[str, Any]] = {}
    for item in files:
        if not isinstance(item, dict) or not isinstance(item.get("path"), str):
            raise IdentityError("generation_file_invalid")
        if item["path"] in result:
            raise IdentityError("generation_file_duplicate")
        result[item["path"]] = item
    return result


def validate(args: argparse.Namespace) -> dict[str, Any]:
    manifest_path = Path(args.manifest).resolve(strict=True)
    skia_dir = Path(args.skia_dir).resolve(strict=True)
    dawn_header = Path(args.dawn_header).resolve(strict=True)
    dawn_library = Path(args.dawn_library).resolve(strict=True)
    expected_dawn, expected_asset = skia_contract(
        load_json(manifest_path, "dependency_manifest"), args.platform
    )

    stamp_path = skia_dir / ".skia-asset-sha256"
    try:
        asset_sha = stamp_path.read_text(encoding="ascii").strip()
    except (OSError, UnicodeError) as error:
        raise IdentityError("provider_asset_stamp_unreadable") from error
    require_sha(asset_sha, SHA256_RE, "provider_asset_stamp_invalid")
    if asset_sha != expected_asset:
        raise IdentityError("provider_asset_not_pinned")

    # This is the canonical archive/receipt/extracted-tree validator. It checks
    # the retained ZIP, every authenticated generation entry, the stamp, and
    # the platform's required Skia/Dawn archives. A matching stamp alone is not
    # provider identity.
    if not skia_fetch.cache_generation_valid(skia_dir, args.platform, expected_asset):
        raise IdentityError("provider_generation_invalid")

    generation_path = skia_dir / ".skia-generation-manifest.json"
    generation = load_json(generation_path, "generation_manifest")
    if generation.get("asset_sha256") != asset_sha:
        raise IdentityError("generation_asset_mismatch")
    files = generation_files(generation)

    try:
        header_relative = dawn_header.relative_to(skia_dir).as_posix()
        library_relative = dawn_library.relative_to(skia_dir).as_posix()
    except ValueError as error:
        raise IdentityError("provider_file_outside_root") from error

    observed_hashes: dict[str, str] = {}
    for label, path, relative in (
        ("dawn_header", dawn_header, header_relative),
        ("dawn_library", dawn_library, library_relative),
    ):
        record = files.get(relative)
        if record is None:
            raise IdentityError(f"{label}_missing_from_generation")
        recorded_sha = require_sha(
            record.get("sha256"), SHA256_RE, f"{label}_generation_sha_invalid"
        )
        observed_sha = sha256_file(path)
        observed_hashes[label] = observed_sha
        if observed_sha != recorded_sha:
            raise IdentityError(f"{label}_generation_sha_mismatch")
        if record.get("size") != path.stat().st_size:
            raise IdentityError(f"{label}_generation_size_mismatch")

    header_dawn = parse_dawn_header(dawn_header)
    if header_dawn != expected_dawn:
        raise IdentityError("dawn_header_manifest_mismatch")

    return {
        "schema": SCHEMA,
        "status": "passed",
        "reason": "ok",
        "provider_identity_status": "passed",
        "expected_asset_sha256": expected_asset,
        "validated_asset_sha256": asset_sha,
        "expected_dawn_revision": expected_dawn,
        "header_dawn_revision": header_dawn,
        "dawn_header_sha256": observed_hashes["dawn_header"],
        "linked_dawn_archive_sha256": observed_hashes["dawn_library"],
        "manifest_sha256": sha256_file(manifest_path),
        "generation_receipt_sha256": sha256_file(generation_path),
    }


def write_receipt(receipt: dict[str, Any], path: str | None) -> None:
    encoded = json.dumps(receipt, sort_keys=True, separators=(",", ":")) + "\n"
    if path:
        Path(path).write_text(encoded, encoding="utf-8")
    sys.stdout.write(encoded)


def write_cmake(receipt: dict[str, Any], path: str | None) -> None:
    if not path or receipt.get("status") != "passed":
        return
    content = (
        f'set(PULP_GPU_AUDIO_EXPECTED_DAWN_SHA "{receipt["expected_dawn_revision"]}")\n'
        f'set(PULP_GPU_AUDIO_EXPECTED_ASSET_SHA256 "{receipt["expected_asset_sha256"]}")\n'
        f'set(PULP_GPU_AUDIO_DAWN_ARCHIVE_SHA256 "{receipt["linked_dawn_archive_sha256"]}")\n'
    )
    Path(path).write_text(content, encoding="utf-8")


def identity_keys() -> tuple[str, ...]:
    return (
        "expected_asset_sha256",
        "validated_asset_sha256",
        "expected_dawn_revision",
        "header_dawn_revision",
        "dawn_header_sha256",
        "linked_dawn_archive_sha256",
        "manifest_sha256",
        "generation_receipt_sha256",
    )


def load_passed_receipt(path: Path, label: str) -> dict[str, Any]:
    receipt = load_json(path.resolve(strict=True), label)
    if (
        receipt.get("schema") != SCHEMA
        or receipt.get("status") != "passed"
        or receipt.get("provider_identity_status") != "passed"
    ):
        raise IdentityError(f"invalid_{label}")
    return receipt


def require_same_identity(
    expected: dict[str, Any], observed: dict[str, Any], reason: str
) -> None:
    if any(expected.get(key) != observed.get(key) for key in identity_keys()):
        raise IdentityError(reason)


def prelink(args: argparse.Namespace) -> dict[str, Any]:
    configured_path = Path(args.configured_receipt)
    configured = load_passed_receipt(configured_path, "configured_receipt")
    current = validate(args)
    require_same_identity(configured, current, "configured_provider_identity_stale")
    current["configured_receipt_sha256"] = sha256_file(configured_path.resolve(strict=True))
    return current


def bind(args: argparse.Namespace) -> dict[str, Any]:
    configured_path = Path(args.configured_receipt)
    prelink_path = Path(args.prelink_receipt)
    configured = load_passed_receipt(configured_path, "configured_receipt")
    linked = load_passed_receipt(prelink_path, "prelink_receipt")
    receipt = validate(args)
    require_same_identity(configured, linked, "prelink_provider_identity_stale")
    require_same_identity(configured, receipt, "configured_provider_identity_stale")
    expected_configured_sha = sha256_file(configured_path.resolve(strict=True))
    if linked.get("configured_receipt_sha256") != expected_configured_sha:
        raise IdentityError("prelink_provider_identity_stale")
    receipt["configured_receipt_sha256"] = expected_configured_sha
    receipt["prelink_receipt_sha256"] = sha256_file(prelink_path.resolve(strict=True))
    executable = Path(args.executable).resolve(strict=True)
    receipt["executable_sha256"] = sha256_file(executable)
    # Preserve the exact chain inputs so downstream consumers can re-hash the
    # receipts rather than trusting caller-supplied digest-shaped metadata.
    receipt["configured_receipt_path"] = str(configured_path.resolve(strict=True))
    receipt["prelink_receipt_path"] = str(prelink_path.resolve(strict=True))
    return receipt


def verify(args: argparse.Namespace) -> dict[str, Any]:
    bound = load_passed_receipt(Path(args.receipt), "bound_receipt")
    current = bind(args)
    for key in (
        *identity_keys(),
        "configured_receipt_sha256",
        "prelink_receipt_sha256",
        "executable_sha256",
    ):
        if bound.get(key) != current.get(key):
            raise IdentityError("bound_provider_identity_stale")
    return current


# Keep the proof inventory independent of the executable being tested. Review
# changes together with the cases in test/test_gpu_dawn_shared_io_a2.cpp.
# Successful assertions per section run, sorted because Catch2 may shuffle
# cases. Keep this independent of the report being verified.
A2_PROOF_CASES = {
    "Dawn A2 provider executes parallel blocks with ordered causal history": (317, 317),
    "Dawn pops all reset scopes before waiting and caps sleep at the deadline": (20,),
    "Dawn A2 encoder failures pop every scope within the original reset budget": (114,),
    "Dawn A2 host scope-storage failure is separate from device OOM": (13,),
    "Dawn A2 refuses unavailable map storage before enqueuing a diagnostic copy": (13,),
    "Dawn A2 zero-budget position map stays pinned until drain": (22,),
    "Dawn A2 matches immutable independent Lite vectors across two tiles": (280, 280),
    "Dawn A2 matches immutable independent Full vectors across two tiles": (280, 280),
    "Dawn A2 preserves the first convolution history independently across blocks": (280, 280, 280, 280),
    "A Dawn A2 program outlives its provider without using it": (13, 13, 14, 14),
    "Dawn A2 fresh epoch clears history and restarts the stream": (43, 43),
    "Dawn A2 reset submit errors cannot publish a fresh epoch": (159,),
    "Dawn A2 history fence failure is exercised and fails closed": (11,),
    "Dawn A2 failure reporting includes a validation scope without queue failure": (26,),
    "Dawn A2 failure closes admission before deferred scope consumption": (35,),
    "Dawn A2 drain retires reverse physical slots within one budget": (75,),
    "Dawn A2 closes admission on delivered queue and map failures before refresh": (194,),
    "Dawn A2 failed first drain closes admission while retry retires accepted work": (82,),
    "A2 expiry cannot publish clean staged work after the callback deadline": (33,),
    "An ordinary staged terminal cannot publish cached success after device loss": (23,),
    "Dawn A2 device loss after registration closes admission before retirement": (33,),
    "Dawn A2 loss pins two accepted blocks and preparation through a busy claim": (40,),
    "Dawn A2 readback cancellation immediately rejects the next slot": (29,),
    "Dawn A2 bindings retain exact physical slots and compact large indices": (21,),
    "Dawn A2 wrappers cannot operate on a replacement model": (21,),
    "Dawn A2 rejects mismatched logical bytes and revoked slot generations": (53,),
    "Dawn A2 rejects a replaced physical slot without advancing sequence or history": (42,),
    "Dawn A2 teardown waits for a position map after the last slot is gone": (19,),
    "A2 cannot publish the output of a block that depends on rejected history": (128, 128),
    "One failed A2 block stops every later block that is already submitted": (47, 47, 47, 47, 48, 48, 48, 48),
    "A2 preparation rejects a health transition despite clean scopes": (33,),
    "Dawn A2 accepted leases survive duplicate submission and late cancellation": (626,),
}

# The only explicit Catch2 sections in the A2 proof are the two vector modes
# below.  Keeping their names in the contract prevents a second run of one
# mode from standing in for the other when the assertion totals happen to
# match.
A2_SECTION_CASES = {
    "Dawn A2 preserves the first convolution history independently across blocks":
        ("Lite", "Full"),
}

# The ordered-history case has two generated storage configurations with equal
# assertion totals. These marker lines are part of each run's identity.
A2_RUN_MARKERS = {
    "Dawn A2 provider executes parallel blocks with ordered causal history":
        ("test_gpu_dawn_shared_io_a2.cpp", (133, 135)),
}

A2_CONFIGURATIONS = {
    "Dawn A2 provider executes parallel blocks with ordered causal history":
        ("ordered:ImportedHostPointer", "ordered:Staged"),
    "Dawn A2 matches immutable independent Lite vectors across two tiles":
        ("vectors:Lite:ordinary:ImportedHostPointer", "vectors:Lite:ordinary:Staged"),
    "Dawn A2 matches immutable independent Full vectors across two tiles":
        ("vectors:Full:ordinary:ImportedHostPointer", "vectors:Full:ordinary:Staged"),
    "Dawn A2 preserves the first convolution history independently across blocks":
        ("vectors:Lite:isolated:ImportedHostPointer", "vectors:Lite:isolated:Staged",
         "vectors:Full:isolated:ImportedHostPointer", "vectors:Full:isolated:Staged"),
    "A Dawn A2 program outlives its provider without using it":
        ("lifetime:release:unprepared", "lifetime:release:prepare",
         "lifetime:retain:unprepared", "lifetime:retain:prepare"),
    "Dawn A2 fresh epoch clears history and restarts the stream":
        ("epoch:ImportedHostPointer", "epoch:Staged"),
    "A2 cannot publish the output of a block that depends on rejected history":
        ("rejected:ImportedHostPointer", "rejected:Staged"),
    "One failed A2 block stops every later block that is already submitted":
        tuple(f"failed:{storage}:{fault}:{rejected}"
              for storage in ("ImportedHostPointer", "Staged")
              for fault in ("RejectA2Dispatch", "RejectA2DispatchDeferred")
              for rejected in (0, 1)),
}

A2_RUN_MARKER_TEXT = (
    "CHECK(static_cast<int>(storage) == static_cast<int>(StorageKind::ImportedHostPointer));",
    "CHECK(static_cast<int>(storage) == static_cast<int>(StorageKind::Staged));",
)


def _source_location(node: dict[str, Any]) -> None:
    location = node.get("source-location")
    if (not isinstance(location, dict) or not isinstance(location.get("filename"), str)
            or not location["filename"] or type(location.get("line")) is not int
            or location["line"] <= 0):
        raise IdentityError("invalid_a2_source_location")


def _json_assertions(nodes: Any) -> int:
    if not isinstance(nodes, list):
        raise IdentityError("invalid_a2_path")
    count = 0
    for node in nodes:
        if not isinstance(node, dict):
            raise IdentityError("invalid_a2_path")
        kind = node.get("kind")
        if kind == "assertion":
            _source_location(node)
            if node.get("status") is not True:
                raise IdentityError("incomplete_a2_assertion")
            count += 1
        elif kind == "section":
            count += _json_assertions(node.get("path"))
        else:
            raise IdentityError("invalid_a2_path")
    return count


def _json_assertion_locations(nodes: Any) -> list[tuple[str, int]]:
    if not isinstance(nodes, list):
        raise IdentityError("invalid_a2_path")
    locations: list[tuple[str, int]] = []
    for node in nodes:
        if not isinstance(node, dict):
            raise IdentityError("invalid_a2_path")
        kind = node.get("kind")
        if kind == "assertion":
            _source_location(node)
            location = node["source-location"]
            locations.append((location["filename"], location["line"]))
        elif kind == "section":
            locations.extend(_json_assertion_locations(node.get("path")))
        else:
            raise IdentityError("invalid_a2_path")
    return locations


def _json_assertion_records(nodes: Any) -> list[tuple[str, int, bool]]:
    if not isinstance(nodes, list):
        raise IdentityError("invalid_a2_path")
    records: list[tuple[str, int, bool]] = []
    for node in nodes:
        if not isinstance(node, dict):
            raise IdentityError("invalid_a2_path")
        kind = node.get("kind")
        if kind == "assertion":
            _source_location(node)
            location = node["source-location"]
            records.append((Path(location["filename"]).name, location["line"], node.get("status") is True))
        elif kind == "section":
            records.extend(_json_assertion_records(node.get("path")))
        else:
            raise IdentityError("invalid_a2_path")
    return records


def _read_a2_manifest(path: Path) -> dict[tuple[str, int], list[tuple[str, int, bool]]]:
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeError) as error:
        raise IdentityError("a2_assertion_manifest_unavailable") from error
    records: dict[tuple[str, int], list[tuple[str, int, bool]]] = {}
    try:
        for line in lines:
            case, run, filename, source_line, status = line.split("\t")
            key = (case, int(run))
            records.setdefault(key, []).append((Path(filename).name, int(source_line), status == "1"))
    except (ValueError, TypeError) as error:
        raise IdentityError("invalid_a2_assertion_manifest") from error
    if not records:
        raise IdentityError("empty_a2_assertion_manifest")
    return records


def _read_a2_configurations(path: Path) -> Counter[str]:
    try:
        return Counter(line for line in path.read_text(encoding="utf-8").splitlines() if line)
    except (OSError, UnicodeError) as error:
        raise IdentityError("a2_configuration_manifest_unavailable") from error


def _json_sections(nodes: Any) -> list[str]:
    if not isinstance(nodes, list):
        raise IdentityError("invalid_a2_path")
    names: list[str] = []
    for node in nodes:
        if not isinstance(node, dict):
            raise IdentityError("invalid_a2_path")
        kind = node.get("kind")
        if kind == "section":
            name = node.get("name")
            if not isinstance(name, str) or not name:
                raise IdentityError("invalid_a2_section")
            _source_location(node)
            names.append(name)
            names.extend(_json_sections(node.get("path")))
        elif kind != "assertion":
            raise IdentityError("invalid_a2_path")
    return names


def _require_totals(row: dict[str, Any], key: str, passed: int) -> None:
    totals = row.get("totals")
    value = totals.get(key) if isinstance(totals, dict) else None
    if (not isinstance(value, dict) or any(type(n) is not int for n in value.values()) or
            value != {"passed": passed, "failed": 0, "fail-but-ok": 0, "skipped": 0}):
        raise IdentityError("incomplete_a2_summary")


def _check_a2_run(case: dict[str, Any], name: str) -> int:
    runs = case.get("runs")
    if not isinstance(runs, list) or not runs:
        raise IdentityError("incomplete_a2_case")
    per_run = []
    for index, run in enumerate(runs):
        if (not isinstance(run, dict) or type(run.get("run-idx")) is not int or
                run["run-idx"] != index):
            raise IdentityError("incomplete_a2_run")
        path = run.get("path")
        if (not isinstance(path, list) or len(path) != 1 or not isinstance(path[0], dict)
                or path[0].get("kind") != "section" or path[0].get("name") != name):
            raise IdentityError("invalid_a2_section")
        _source_location(path[0])
        nested_sections = _json_sections(path[0].get("path"))
        expected_sections = A2_SECTION_CASES.get(name, ())
        if len(nested_sections) > 1 or (nested_sections and nested_sections[0] not in expected_sections):
            raise IdentityError("unexpected_a2_section")
        assertions = _json_assertions(path)
        locations = _json_assertion_locations(path)
        marker = A2_RUN_MARKERS.get(name)
        if marker:
            marker_file, marker_lines = marker
            source = next((Path(filename) for filename, _ in locations
                           if Path(filename).name == marker_file and Path(filename).exists()), None)
            expected_marker_lines = marker_lines
            if source is not None:
                found = tuple(index + 1 for index, line in enumerate(source.read_text(encoding="utf-8").splitlines())
                              if any(text in line for text in A2_RUN_MARKER_TEXT))
                if len(found) != len(marker_lines):
                    raise IdentityError("a2_run_marker_source_mismatch")
                expected_marker_lines = found
            if index >= len(expected_marker_lines):
                raise IdentityError("missing_a2_run_identity")
            expected_marker = expected_marker_lines[index]
            observed_markers = {line for filename, line in locations
                                if Path(filename).name == marker_file and line in marker_lines}
            if observed_markers != {expected_marker}:
                raise IdentityError("missing_a2_run_identity")
        if not assertions:
            raise IdentityError("empty_a2_run")
        _require_totals(run, "assertions", assertions)
        per_run.append(assertions)
    if name in A2_SECTION_CASES:
        observed = []
        for run in runs:
            observed.extend(_json_sections(run["path"][0].get("path")))
        expected = A2_SECTION_CASES[name] * (len(runs) // len(A2_SECTION_CASES[name]))
        if tuple(sorted(observed)) != tuple(sorted(expected)):
            raise IdentityError("unexpected_a2_section_inventory")
    elif any(_json_sections(run["path"][0].get("path")) for run in runs):
        raise IdentityError("unexpected_a2_section")
    if tuple(sorted(per_run)) != A2_PROOF_CASES[name]:
        raise IdentityError("unexpected_a2_assertion_inventory")
    count = sum(per_run)
    _require_totals(case, "assertions", count)
    return count


def _check_a2_report(root: dict[str, Any]) -> tuple[int, int]:
    # Catch2 XML omits successful static assertions even with --success.
    # JSON v2 includes those rows and each individual run of nested sections.
    metadata = root.get("metadata")
    test_run = root.get("test-run")
    if (type(root.get("version")) is not int or root["version"] != 2
            or not isinstance(metadata, dict) or metadata.get("catch2-version") != "3.16.1"
            or metadata.get("name") != "pulp-gpu-dawn-shared-io-a2-probe"
            or not isinstance(test_run, dict)
            or any("filters" in row for row in (root, metadata, test_run))):
        raise IdentityError("invalid_a2_report")
    cases = test_run.get("test-cases")
    if not isinstance(cases, list) or len(cases) != len(A2_PROOF_CASES):
        raise IdentityError("incomplete_a2_probe")
    remaining = set(A2_PROOF_CASES)
    total = 0
    for case in cases:
        info = case.get("test-info") if isinstance(case, dict) else None
        name = info.get("name") if isinstance(info, dict) else None
        if not isinstance(name, str) or name not in remaining:
            raise IdentityError("unexpected_a2_case")
        remaining.remove(name)
        total += _check_a2_run(case, name)
    _require_totals(test_run, "assertions", total)
    _require_totals(test_run, "test-cases", len(cases))
    return len(cases), total


def qualify_a2(args: argparse.Namespace) -> dict[str, Any]:
    """Run the verified probe itself. Catch2 can return zero with skipped cases."""
    receipt = verify(args)
    executable = Path(args.executable).resolve(strict=True)
    if executable.name != "pulp-gpu-dawn-shared-io-a2-probe":
        raise IdentityError("unexpected_a2_probe")
    with tempfile.TemporaryDirectory() as directory:
        snapshot = Path(directory) / executable.name
        shutil.copy2(executable, snapshot)
        if sha256_file(snapshot) != receipt["executable_sha256"]:
            raise IdentityError("a2_probe_changed")
        report = Path(directory) / "a2.json"
        manifest = Path(directory) / "assertions.tsv"
        configurations = Path(directory) / "configurations.txt"
        environment = os.environ.copy()
        environment["PULP_A2_ASSERTION_MANIFEST"] = str(manifest)
        environment["PULP_A2_CONFIGURATION_MANIFEST"] = str(configurations)
        try:
            run = subprocess.run(
                [str(snapshot), "--warn", "NoAssertions", "--reporter", "json", "--out", str(report)],
                check=False, timeout=90, env=environment,
            )
            if run.returncode != 0:
                raise IdentityError(f"a2_probe_exit_{run.returncode}")
            evidence = load_json(report, "a2_probe_evidence")
            cases, assertions = _check_a2_report(evidence)
            expected_records = _read_a2_manifest(manifest)
            observed_records: dict[tuple[str, int], list[tuple[str, int, bool]]] = {}
            for case in evidence["test-run"]["test-cases"]:
                name = case["test-info"]["name"]
                for partial in case["runs"]:
                    observed_records[(name, partial["run-idx"])] = _json_assertion_records(partial["path"])
            if observed_records != expected_records:
                raise IdentityError("a2_assertion_inventory_mismatch")
            observed_configurations = _read_a2_configurations(configurations)
            expected_configurations = Counter(
                configuration for values in A2_CONFIGURATIONS.values() for configuration in values
            )
            if observed_configurations != expected_configurations:
                raise IdentityError("a2_configuration_inventory_mismatch")
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise IdentityError("a2_probe_evidence_unavailable") from exc
        if sha256_file(snapshot) != receipt["executable_sha256"]:
            raise IdentityError("a2_probe_changed")
    return {**receipt, "a2_cases_passed": cases, "a2_assertions_passed": assertions}


def add_identity_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--platform", required=True)
    parser.add_argument("--skia-dir", required=True)
    parser.add_argument("--dawn-header", required=True)
    parser.add_argument("--dawn-library", required=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="command", required=True)
    validate_parser = subparsers.add_parser("validate")
    add_identity_arguments(validate_parser)
    validate_parser.add_argument("--result")
    validate_parser.add_argument("--cmake-output")
    prelink_parser = subparsers.add_parser("prelink")
    add_identity_arguments(prelink_parser)
    prelink_parser.add_argument("--configured-receipt", required=True)
    prelink_parser.add_argument("--result", required=True)
    bind_parser = subparsers.add_parser("bind")
    add_identity_arguments(bind_parser)
    bind_parser.add_argument("--configured-receipt", required=True)
    bind_parser.add_argument("--prelink-receipt", required=True)
    bind_parser.add_argument("--executable", required=True)
    bind_parser.add_argument("--result", required=True)
    verify_parser = subparsers.add_parser("verify", aliases=["qualify-a2"])
    add_identity_arguments(verify_parser)
    verify_parser.add_argument("--configured-receipt", required=True)
    verify_parser.add_argument("--prelink-receipt", required=True)
    verify_parser.add_argument("--executable", required=True)
    verify_parser.add_argument("--receipt", required=True)
    args = parser.parse_args(argv)
    try:
        if args.command == "validate":
            receipt = validate(args)
        elif args.command == "prelink":
            receipt = prelink(args)
        elif args.command == "bind":
            receipt = bind(args)
        elif args.command == "qualify-a2":
            receipt = qualify_a2(args)
        else:
            receipt = verify(args)
    except (IdentityError, FileNotFoundError) as error:
        reason = str(error) if isinstance(error, IdentityError) else "provider_path_missing"
        receipt = {
            "schema": SCHEMA,
            "status": "failed",
            "reason": reason,
            "provider_identity_status": "failed",
        }
        write_receipt(receipt, getattr(args, "result", None))
        return 1
    write_receipt(receipt, getattr(args, "result", None))
    write_cmake(receipt, getattr(args, "cmake_output", None))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
