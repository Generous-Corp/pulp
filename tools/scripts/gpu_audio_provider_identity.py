#!/usr/bin/env python3
"""Validate the exact Skia/Dawn provider used by the GPU-audio proof."""

from __future__ import annotations

import argparse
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
    "Dawn A2 provider executes parallel blocks with ordered causal history": (316, 316),
    "Dawn pops all reset scopes before waiting and caps sleep at the deadline": (20,),
    "Dawn A2 encoder failures pop every scope within the original reset budget": (28, 28, 29, 29),
    "Dawn A2 host scope-storage failure is separate from device OOM": (13,),
    "Dawn A2 refuses unavailable map storage before enqueuing a diagnostic copy": (13,),
    "Dawn A2 zero-budget position map stays pinned until drain": (22,),
    "Dawn A2 matches immutable independent Lite vectors across two tiles": (280, 280),
    "Dawn A2 matches immutable independent Full vectors across two tiles": (280, 280),
    "Dawn A2 preserves the first convolution history independently across blocks": (280, 280, 280, 280),
    "A Dawn A2 program outlives its provider without using it": (13, 13, 14, 14),
    "Dawn A2 fresh epoch clears history and restarts the stream": (43, 43),
    "Dawn A2 reset submit errors cannot publish a fresh epoch": (23, 26, 26, 26, 28, 30),
    "Dawn A2 history fence failure is exercised and fails closed": (11,),
    "Dawn A2 failure reporting includes a validation scope without queue failure": (26,),
    "Dawn A2 failure closes admission before deferred scope consumption": (35,),
    "Dawn A2 drain retires reverse physical slots within one budget": (75,),
    "Dawn A2 closes admission on delivered queue and map failures before refresh": (48, 48, 48, 50),
    "Dawn A2 failed first drain closes admission while retry retires accepted work": (36, 46),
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
    "A2 cannot publish the output of a block that depends on rejected history": (31, 31, 31, 31, 33, 33, 33, 33),
    "One failed A2 block stops every later block that is already submitted": (47, 47, 47, 47, 48, 48, 48, 48),
    "A2 preparation rejects a health transition despite clean scopes": (16, 17),
    "Dawn A2 accepted leases survive duplicate submission and late cancellation": (313, 313),
}


# Catch2 reports exactly the same assertion locations for some generators.
# Pin the named section tree and *ordered* source rows, including repeats in
# loops. Only case/run order and the checkout prefix vary across invocations.
A2_PATHS_SHA256 = "3996802779905018a0d543164c35503ebab4e1f6e288b330b331349bb8859162"
A2_EXPRESSIONS_SHA256 = "f1a912d64795a878ebb5548db48bee5ea7fbc51d5b3290a0a8207c887ee736b0"


def _source_line(node: dict[str, Any]) -> int:
    location = node.get("source-location")
    if not isinstance(location, dict):
        raise IdentityError("invalid_a2_location")
    filename, line = location.get("filename"), location.get("line")
    if (not isinstance(filename, str)
            or Path(filename).parts[-2:] != ("test", "test_gpu_dawn_shared_io_a2.cpp")
            or type(line) is not int or line < 1):
        raise IdentityError("invalid_a2_location")
    return line


def _section_rows(section: dict[str, Any], lines: list[int]) -> tuple:
    nodes = section.get("path")
    name = section.get("name")
    if not isinstance(nodes, list) or not isinstance(name, str) or not name:
        raise IdentityError("invalid_a2_path")
    rows = []
    for node in nodes:
        if not isinstance(node, dict):
            raise IdentityError("invalid_a2_path")
        kind = node.get("kind")
        if kind == "assertion":
            if node.get("status") is not True:
                raise IdentityError("incomplete_a2_assertion")
            line = _source_line(node)
            rows.append(line)
            lines.append(line)
        elif kind == "section":
            rows.append(_section_rows(node, lines))
        else:
            raise IdentityError("invalid_a2_path")
    return name, _source_line(section), tuple(rows)


def _paths_sha256(paths: dict[str, list]) -> str:
    data = json.dumps(paths, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(data).hexdigest()


def _require_totals(row: dict[str, Any], key: str, passed: int) -> None:
    totals = row.get("totals")
    value = totals.get(key) if isinstance(totals, dict) else None
    if (not isinstance(value, dict) or any(type(n) is not int for n in value.values()) or
            value != {"passed": passed, "failed": 0, "fail-but-ok": 0, "skipped": 0}):
        raise IdentityError("incomplete_a2_summary")


def _check_a2_run(case: dict[str, Any], name: str) -> tuple[int, list, list[int]]:
    runs = case.get("runs")
    if not isinstance(runs, list) or not runs:
        raise IdentityError("incomplete_a2_case")
    per_run = []
    paths = []
    lines = []
    for index, run in enumerate(runs):
        if (not isinstance(run, dict) or type(run.get("run-idx")) is not int or
                run["run-idx"] != index):
            raise IdentityError("incomplete_a2_run")
        path = run.get("path")
        if (not isinstance(path, list) or len(path) != 1 or not isinstance(path[0], dict)
                or path[0].get("kind") != "section" or path[0].get("name") != name):
            raise IdentityError("invalid_a2_section")
        start = len(lines)
        rows = _section_rows(path[0], lines)
        assertions = len(lines) - start
        if rows in paths:
            raise IdentityError("duplicate_a2_run")
        paths.append(rows)
        if not assertions:
            raise IdentityError("empty_a2_run")
        _require_totals(run, "assertions", assertions)
        per_run.append(assertions)
    if tuple(sorted(per_run)) != A2_PROOF_CASES[name]:
        raise IdentityError("unexpected_a2_assertion_inventory")
    count = sum(per_run)
    _require_totals(case, "assertions", count)
    # For each generator the nested name distinguishes its branches.
    paths.sort(key=lambda row: json.dumps(row, separators=(",", ":")))
    return count, paths, lines


def _check_a2_report(root: dict[str, Any]) -> tuple[int, list[int]]:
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
    paths = {}
    remaining = set(A2_PROOF_CASES)
    lines = []
    for case in cases:
        info = case.get("test-info") if isinstance(case, dict) else None
        name = info.get("name") if isinstance(info, dict) else None
        if not isinstance(name, str) or name not in remaining:
            raise IdentityError("unexpected_a2_case")
        remaining.remove(name)
        _, paths[name], case_lines = _check_a2_run(case, name)
        lines.extend(case_lines)
    if _paths_sha256(paths) != A2_PATHS_SHA256:
        raise IdentityError("unexpected_a2_proof_rows")
    _require_totals(test_run, "assertions", len(lines))
    _require_totals(test_run, "test-cases", len(cases))
    return len(cases), lines


def qualify_a2(args: argparse.Namespace) -> dict[str, Any]:
    """Run the verified probe itself. Catch2 can return zero with skipped cases."""
    receipt = verify(args)
    executable = Path(args.executable).resolve(strict=True)
    if executable.name != "pulp-gpu-dawn-shared-io-a2-probe":
        raise IdentityError("unexpected_a2_probe")
    with tempfile.TemporaryDirectory() as directory:
        report = Path(directory) / "a2.json"
        expressions = Path(directory) / "expressions.tsv"
        # Execute a private snapshot of the verified bytes. A concurrent link
        # must not change the image between binding verification and launch.
        snapshot = Path(directory) / executable.name
        try:
            shutil.copyfile(executable, snapshot)
            snapshot.chmod(0o500)
            if sha256_file(snapshot) != receipt["executable_sha256"]:
                raise IdentityError("a2_probe_changed")
            run = subprocess.run(
                [str(snapshot), "--warn", "NoAssertions", "--reporter", "json", "--out", str(report)],
                check=False, timeout=90,
                env=dict(os.environ, PULP_A2_ASSERTION_MANIFEST=str(expressions)),
            )
            if run.returncode != 0:
                raise IdentityError(f"a2_probe_exit_{run.returncode}")
            if sha256_file(snapshot) != receipt["executable_sha256"]:
                raise IdentityError("a2_probe_changed")
            cases, lines = _check_a2_report(load_json(report, "a2_probe_evidence"))
            # Catch2 JSON omits assertion text. Match each listener row to
            # its executed assertion before sorting away case and run order.
            rows = expressions.read_bytes().splitlines(keepends=True)
            if len(rows) != len(lines) or any(
                    not row.startswith(f"{line}\t".encode("ascii")) for line, row in zip(lines, rows)):
                raise IdentityError("a2_expressions_order_mismatch")
            digest = hashlib.sha256(b"".join(sorted(rows))).hexdigest()
            if digest != A2_EXPRESSIONS_SHA256:
                raise IdentityError("a2_expressions_mismatch")
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise IdentityError("a2_probe_evidence_unavailable") from exc
    if sha256_file(executable) != receipt["executable_sha256"]:
        raise IdentityError("a2_probe_changed")
    return {**receipt, "a2_cases_passed": cases, "a2_assertions_passed": len(lines),
            "a2_paths_sha256": A2_PATHS_SHA256, "a2_expressions_sha256": digest}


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
