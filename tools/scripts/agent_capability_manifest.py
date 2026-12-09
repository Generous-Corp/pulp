#!/usr/bin/env python3
"""Build and validate Pulp's installed agent capability contract.

The consumer manifest describes design-time public API facts. Runtime grants,
instances, activation, policy, risk decisions, and receipts belong to the
unified control platform and are rejected here.
"""
from __future__ import annotations

import argparse
import copy
import importlib.util
import json
import os
import pathlib
import re
import subprocess
import sys
from typing import Any

import agent_capability_fingerprints as fingerprint_store
import agent_capability_store as store
import agent_capability_surface as surface
import json_schema_lite
from gate_common import git_comparison_receipt as history_receipt
from agent_capability_evolution import (
    contract_payload,
    manifest_evolution_problems as evolution_problems,
    surface_evolution_problems,
)
from agent_capability_history import (
    HISTORY_FILE,
    HISTORY_SCHEMA,
    SNAPSHOT,
    _git_json,
    _git_output,
    _resolve_protected_comparison,
    _resolve_protected_tip,
    append_only_history_problems,
    history_document,
    history_problems,
    pending_counters,
    protected_base_problems,
    HistoryFormatError,
    rendered_history,
    state_is_recorded,
    stored_history_problems,
    updated_history_entries,
)
from agent_capability_registry import (
    CAPABILITY_TOMBSTONES,
    EXPORTS,
    REVIEWED_HEADERS,
    REVIEWED_MINIMAL_TARGETS,
    SURFACE_TOMBSTONES,
)
from agent_capability_transaction import recover_transaction, write_transaction


SCHEMA = "pulp.agent-capabilities.v1"
SCHEMA_MINOR = 1
MANIFEST_REVISION = 100
SURFACE_INVENTORY_VERSION = 257
WRITE_TRANSACTION_FILE = pathlib.Path(
    "tools/agent-capabilities/.capability-write-transaction.json"
)
MANIFEST_SCHEMA_FILE = pathlib.Path(
    "docs/status/agent-capabilities.schema.json"
)
COMPILE_FIXTURE = pathlib.Path("test/test_agent_capability_compile.cpp")
DOMAINS = {"signal", "music", "midi", "audio", "timebase", "timeline", "sequence", "offline"}
ROOT_DOMAINS = {item["domain"] for item in surface.PUBLIC_ROOTS}
RT_CLASSES = {"audio", "control", "any", "offline", "mixed"}
STATUSES = {
    "stable",
    "usable",
    "experimental",
    "partial",
    "unsupported",
    "deprecated",
}
BINDING_KINDS = {"cpp_type", "cpp_function"}
EVOLUTION_STATES = {"active", "deprecated"}
REQUIRED_FEATURES = [
    "capability-contract-version-v1",
    "coverage-state-v1",
    "design-runtime-separation-v1",
    "determinism-contract-v1",
    "tombstones-v1",
    "typed-bindings-v1",
]
FORBIDDEN_NUMERIC_CONTRACT_FIELDS = {"min", "max", "default", "range", "choices"}
FORBIDDEN_RUNTIME_CONTROL_FIELDS = {
    "activation",
    "authorization",
    "authorizations",
    "consent",
    "grant",
    "grants",
    "instance",
    "instance_id",
    "operation",
    "operation_id",
    "operations",
    "policies",
    "policy",
    "receipt",
    "receipts",
    "revocation",
    "risk",
    "risk_class",
    "session",
    "session_id",
}

def repo_root() -> pathlib.Path:
    path = pathlib.Path(__file__).resolve()
    for parent in path.parents:
        if (parent / "CMakeLists.txt").exists() and (parent / "core").is_dir():
            return parent
    raise SystemExit("agent-capabilities: could not locate the repository root")


def strip_private(value: Any) -> Any:
    if isinstance(value, dict):
        return {
            key: strip_private(item)
            for key, item in value.items()
            if not key.startswith("_")
        }
    if isinstance(value, list):
        return [strip_private(item) for item in value]
    return copy.deepcopy(value)


def public_rows() -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for source in EXPORTS:
        row = strip_private(source)
        row["contract_digest"] = surface.canonical_digest(contract_payload(row))
        rows.append(row)
    return rows


def reviewed_fingerprints(root: pathlib.Path) -> dict[str, str]:
    """{include: reviewed digest} from tools/agent-capabilities/fingerprints/.

    Raises RuntimeError for a fragment directory that does not read."""
    try:
        return store.load_fingerprints(root)
    except store.StoreError as error:
        raise RuntimeError(str(error)) from error


def binding_claims(root: pathlib.Path | None = None) -> list[dict[str, Any]]:
    return fingerprint_store.claims(EXPORTS, reviewed_fingerprints(root or repo_root()))


def legacy_signal_projection(root: pathlib.Path) -> dict[str, Any]:
    path = root / "tools/dsp_vocabulary.py"
    spec = importlib.util.spec_from_file_location("pulp_dsp_vocabulary_source", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"could not load {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.scan_headers()


def build_surface(root: pathlib.Path) -> tuple[dict[str, Any], list[str]]:
    reviewed = reviewed_fingerprints(root)
    claims = fingerprint_store.claims(EXPORTS, reviewed)
    discovered = surface.discover_headers(root)
    inventoried_claims = [item for item in claims if item["include"] in discovered]
    external_problems: list[str] = fingerprint_store.problems(EXPORTS, reviewed)
    for item in claims:
        include = item["include"]
        if include in discovered or item["fingerprint"] is None:
            continue
        matches = list((root / "core").glob(f"*/include/{include}"))
        if len(matches) != 1:
            external_problems.append(
                f"non-inventoried public binding header must resolve exactly once: {include}"
            )
            continue
        actual = surface.file_fingerprint(matches[0])
        if actual != item["fingerprint"]:
            external_problems.append(
                f"public header fingerprint mismatch for {include}: "
                f"expected {item['fingerprint']}, measured {actual}"
            )
        if include not in REVIEWED_MINIMAL_TARGETS:
            external_problems.append(
                f"non-inventoried public binding header has no reviewed target owner: {include}"
            )
    document, problems = surface.build_surface_document(
        root,
        binding_claims=inventoried_claims,
        reviewed_headers=REVIEWED_HEADERS,
        tombstones=SURFACE_TOMBSTONES,
        baseline=surface.load_baseline(root),
        known_capability_keys={row["key"] for row in EXPORTS},
        inventory_version=SURFACE_INVENTORY_VERSION,
    )
    return document, external_problems + problems


def coverage_from_surface(
    surface_document: dict[str, Any], rows: list[dict[str, Any]]
) -> dict[str, Any]:
    domains: dict[str, dict[str, Any]] = {}
    for domain in sorted(DOMAINS):
        domains[domain] = {
            "state": "partial" if domain in ROOT_DOMAINS or domain == "timeline"
            else "not_inventoried",
            "capabilities": sum(row["domain"] == domain for row in rows),
        }
    return {
        "state": "partial",
        "absence_semantics": "unknown",
        "domains": domains,
    }


def document(root: pathlib.Path | None = None) -> dict[str, Any]:
    root = root or repo_root()
    rows = sorted(public_rows(), key=lambda row: row["key"])
    surface_document, problems = build_surface(root)
    if problems:
        raise RuntimeError("; ".join(problems))
    counts = {
        domain: sum(row["domain"] == domain for row in rows)
        for domain in sorted(DOMAINS)
    }
    return {
        "$schema": "agent-capabilities.schema.json",
        "schema": SCHEMA,
        "schema_minor": SCHEMA_MINOR,
        "manifest_revision": MANIFEST_REVISION,
        "required_features": REQUIRED_FEATURES,
        "coverage": coverage_from_surface(surface_document, rows),
        "capabilities": rows,
        "tombstones": sorted(CAPABILITY_TOMBSTONES, key=lambda row: row["key"]),
        "counts": {"total": len(rows), "by_domain": counts},
        "compatibility": {
            "signal_vocabulary": {
                "schema": "pulp.signal-vocabulary.compat.v1",
                "source": (
                    "curated manifest regeneration scan of public signal headers"
                ),
                "entries": legacy_signal_projection(root),
            }
        },
    }


def compile_fixture() -> str:
    public = public_rows()
    includes = sorted(
        {item["include"] for row in public for item in row["bindings"]}
    )
    lines = [
        "// Generated by tools/scripts/agent_capability_manifest.py --write.",
        "// Every typed binding is mechanically referenced below.",
        "// clang-format off",
        "",
    ]
    lines.extend(f"#include <{header}>" for header in includes)
    lines.extend(["", "int main() {"])
    binding_index = 0
    source_by_key = {row["key"]: row for row in EXPORTS}
    for row in sorted(public, key=lambda item: item["key"]):
        lines.extend(["    {", f"        // {row['key']}"])
        for item in row["bindings"]:
            name = item["qualified_name"]
            if item["kind"] == "cpp_type":
                lines.append(f"        static_assert(sizeof({name}) > 0);")
            else:
                source_binding = next(
                    candidate
                    for candidate in source_by_key[row["key"]]["bindings"]
                    if candidate["role"] == item["role"]
                    and candidate["qualified_name"] == name
                )
                address = source_binding.get("_address_expression", f"&{name}")
                # `auto *` cannot represent a pointer-to-member. Preserve the
                # reference against optimization while allowing both ordinary
                # function pointers and member-function pointers.
                lines.append(
                    f"        auto volatile binding_{binding_index} = {address};"
                )
                lines.append(f"        (void)binding_{binding_index};")
            binding_index += 1
        for probe in render_link_probes(source_by_key[row["key"]]):
            lines.append(f"        {probe}")
        lines.append("    }")
    lines.extend(["    return 0;", "}", "", "// clang-format on", ""])
    return "\n".join(lines)


def _render_link_probe(probe: dict[str, Any], index: int) -> str:
    if "setup" in probe:
        call = _render_link_probe({key: value for key, value in probe.items() if key != "setup"}, index)
        return "{ " + probe["setup"] + " " + call + " }"
    binding = probe["binding"]
    arguments = probe["arguments"]
    operation = probe["operation"]
    if operation == "construct":
        return (
            f"{binding} probe_value_{index}{{{arguments}}}; "
            f"(void)probe_value_{index};"
        )
    if operation == "member_call":
        return (
            f"{binding} probe_value_{index}{{}}; "
            f"(void)probe_value_{index}.{probe['member']}({arguments});"
        )
    if operation == "function_call":
        return f"(void){binding}({arguments});"
    if operation == "member_function_call":
        member = binding.rsplit("::", 1)[-1]
        return f"(void)({probe['object']}).{member}({arguments});"
    raise ValueError(f"unsupported link probe operation: {operation!r}")


def render_link_probes(row: dict[str, Any]) -> list[str]:
    return [
        _render_link_probe(probe, index)
        for index, probe in enumerate(row["_link_probes"])
    ]


def render_link_probe(row: dict[str, Any]) -> str:
    """Render all operational probes for one installed consumer source."""
    return " ".join(render_link_probes(row))


def _link_probe_problems(row: dict[str, Any]) -> list[str]:
    key = row.get("key", "<unknown>")
    probes = row.get("_link_probes")
    if not isinstance(probes, list) or not probes:
        return [f"{key} requires operational installed-consumer probes"]
    binding_entries = [
        ((item["role"], item["qualified_name"]), item["kind"])
        for item in row.get("bindings", [])
        if isinstance(item, dict)
        and isinstance(item.get("role"), str)
        and isinstance(item.get("qualified_name"), str)
    ]
    bindings = dict(binding_entries)
    problems: list[str] = []
    if len(binding_entries) != len(bindings):
        problems.append(f"{key} advertised bindings repeat a role/name probe identity")
    probed_bindings: list[tuple[str, str]] = []
    for index, probe in enumerate(probes):
        where = f"{key} link probe[{index}]"
        if not isinstance(probe, dict):
            problems.append(f"{where} must be an object")
            continue
        operation = probe.get("operation")
        required = {"role", "binding", "operation", "arguments"}
        if operation == "member_call":
            required.add("member")
        if operation == "member_function_call":
            required.add("object")
        if "setup" in probe:
            required.add("setup")
            if not isinstance(probe["setup"], str) or not probe["setup"]:
                problems.append(f"{where} setup must be a nonempty C++ statement string")
        if set(probe) != required:
            problems.append(f"{where} fields are not exact for {operation!r}")
            continue
        binding = (probe.get("role"), probe.get("binding"))
        if binding not in bindings:
            problems.append(f"{where} must name an advertised binding")
            continue
        probed_bindings.append(binding)
        if not isinstance(probe.get("arguments"), str):
            problems.append(f"{where} arguments must be a C++ argument string")
        if operation in {"construct", "member_call"} and bindings[binding] != "cpp_type":
            problems.append(f"{where} {operation} requires a cpp_type binding")
        if (
            operation in {"function_call", "member_function_call"}
            and bindings[binding] != "cpp_function"
        ):
            problems.append(f"{where} {operation} requires a cpp_function binding")
        if operation == "member_call" and not re.fullmatch(
            r"[A-Za-z_][A-Za-z0-9_]*", probe.get("member", "")
        ):
            problems.append(f"{where} member_call has an invalid member")
        if operation == "member_function_call":
            if not isinstance(probe.get("object"), str) or not probe["object"]:
                problems.append(f"{where} member_function_call requires an object expression")
            if not re.fullmatch(
                r"(?:::)?[A-Za-z_][A-Za-z0-9_:<>]*::[A-Za-z_][A-Za-z0-9_]*",
                str(probe.get("binding", "")),
            ):
                problems.append(f"{where} member_function_call has an invalid binding")
        if operation not in {
            "construct",
            "member_call",
            "function_call",
            "member_function_call",
        }:
            problems.append(f"{where} operation is invalid")
        try:
            _render_link_probe(probe, index)
        except (KeyError, TypeError, ValueError) as error:
            problems.append(f"{where} could not render: {error}")
    if len(probed_bindings) != len(set(probed_bindings)):
        problems.append(f"{key} operational probes repeat an advertised binding")
    missing = sorted(set(bindings) - set(probed_bindings))
    if missing:
        problems.append(
            f"{key} advertised bindings lack operational probes: "
            + ", ".join(f"{role}:{name}" for role, name in missing)
        )
    extra = sorted(set(probed_bindings) - set(bindings))
    if extra:
        problems.append(
            f"{key} operational probes name unknown bindings: "
            + ", ".join(f"{role}:{name}" for role, name in extra)
        )
    try:
        render_link_probes(row)
    except (KeyError, TypeError, ValueError) as error:
        problems.append(f"{key} operational probes could not render: {error}")
    return problems












def validate(doc: Any, root: pathlib.Path) -> list[str]:
    schema_path = root / MANIFEST_SCHEMA_FILE
    if not schema_path.is_file():
        return [f"manifest schema is missing: {schema_path}"]
    schema_document = json.loads(schema_path.read_text())
    problems = json_schema_lite.validate(doc, schema_document)
    if not isinstance(doc, dict):
        return problems
    if doc.get("schema") != SCHEMA:
        problems.append(f"schema must be exactly {SCHEMA}")
    if doc.get("schema_minor") != SCHEMA_MINOR:
        problems.append(f"schema_minor must be exactly {SCHEMA_MINOR}")
    revision = doc.get("manifest_revision")
    if isinstance(revision, bool) or not isinstance(revision, int) or revision < 1:
        problems.append("manifest_revision must be a positive integer")
    if doc.get("required_features") != REQUIRED_FEATURES:
        problems.append("required_features must be the sorted supported feature set")

    rows = doc.get("capabilities")
    if not isinstance(rows, list):
        return problems
    required_features = doc.get("required_features")
    if (
        isinstance(required_features, list)
        and "determinism-contract-v1" in required_features
    ):
        for index, row in enumerate(rows):
            if isinstance(row, dict) and "determinism" not in row:
                problems.append(
                    f"capabilities[{index}] requires determinism because the manifest "
                    "requires determinism-contract-v1"
                )
    expected_rows = {row["key"]: row for row in public_rows()}
    for source_row in EXPORTS:
        problems.extend(_link_probe_problems(source_row))
    expected_bindings = {
        key: {_binding_contract(item) for item in row["bindings"]}
        for key, row in expected_rows.items()
    }
    forge_path = root / "docs/status/forge-catalog.json"
    forge_keys: set[str] = set()
    if forge_path.exists():
        forge_keys = {
            row.get("key")
            for row in json.loads(forge_path.read_text()).get("nodes", [])
        }

    seen: set[str] = set()
    for index, row in enumerate(rows):
        where = f"capabilities[{index}]"
        if not isinstance(row, dict):
            continue
        key = row.get("key")
        if isinstance(key, str):
            if key in seen:
                problems.append(f"duplicate capability key: {key}")
            seen.add(key)
        if row.get("domain") not in DOMAINS:
            problems.append(f"{where} has invalid domain {row.get('domain')!r}")
        if row.get("rt_class") not in RT_CLASSES:
            problems.append(f"{where} has invalid rt_class {row.get('rt_class')!r}")
        if row.get("status") not in STATUSES:
            problems.append(f"{where} has invalid status {row.get('status')!r}")
        if row.get("status") == "planned":
            problems.append(f"{where} may not advertise planned work")
        version = row.get("contract_version")
        if not _valid_version(version, minimum_major=1):
            problems.append(
                f"{where}.contract_version must have major >= 1 and minor >= 0"
            )
        expected_digest = surface.canonical_digest(contract_payload(row))
        if row.get("contract_digest") != expected_digest:
            problems.append(f"{where}.contract_digest does not match its contract")

        evolution = row.get("evolution")
        if isinstance(evolution, dict):
            state = evolution.get("state")
            if state not in EVOLUTION_STATES:
                problems.append(f"{where}.evolution.state is invalid")
            introduced = evolution.get("introduced_in")
            if not _valid_version(introduced):
                problems.append(f"{where}.evolution.introduced_in is invalid")
            elif _valid_version(version, minimum_major=1) and _version_tuple(
                introduced
            ) > _version_tuple(version):
                problems.append(
                    f"{where}.evolution.introduced_in exceeds contract_version"
                )
            if state == "active":
                if set(evolution) != {"state", "introduced_in"}:
                    problems.append(f"{where}.evolution active fields are not exact")
                if row.get("status") == "deprecated":
                    problems.append(f"{where} active capability may not be deprecated")
            if state == "deprecated":
                if set(evolution) != {
                    "state",
                    "introduced_in",
                    "deprecated_in",
                    "replacement_key",
                }:
                    problems.append(f"{where}.evolution deprecated fields are not exact")
                deprecated = evolution.get("deprecated_in")
                if not _valid_version(deprecated):
                    problems.append(f"{where}.evolution.deprecated_in is invalid")
                elif _valid_version(introduced) and _valid_version(
                    version, minimum_major=1
                ) and not (
                    _version_tuple(introduced)
                    <= _version_tuple(deprecated)
                    <= _version_tuple(version)
                ):
                    problems.append(
                        f"{where}.evolution versions must satisfy introduced <= "
                        "deprecated <= contract"
                    )
                if row.get("status") != "deprecated":
                    problems.append(
                        f"{where} deprecated evolution requires deprecated status"
                    )
                replacement = evolution.get("replacement_key")
                if replacement is not None and not isinstance(replacement, str):
                    problems.append(f"{where}.evolution.replacement_key is invalid")

        binding_identities: set[tuple[Any, ...]] = set()
        binding_contracts: set[tuple[Any, ...]] = set()
        for binding_index, item in enumerate(row.get("bindings", [])):
            if not isinstance(item, dict):
                continue
            binding_where = f"{where}.bindings[{binding_index}]"
            identity = tuple(
                _identity_value(item.get(field))
                for field in (
                    "role",
                    "kind",
                    "include",
                    "qualified_name",
                    "target",
                )
            )
            if identity in binding_identities:
                problems.append(f"{binding_where} duplicates another typed binding")
            binding_identities.add(identity)
            contract = _binding_contract(item)
            binding_contracts.add(contract)
            if (
                not isinstance(key, str)
                or key not in expected_bindings
                or contract not in expected_bindings[key]
            ):
                problems.append(
                    f"{binding_where} advertises a binding outside curated exports"
                )
            include = item.get("include")
            if isinstance(include, str) and not list(
                root.glob(f"core/*/include/{include}")
            ):
                problems.append(f"{binding_where} advertises missing include {include}")
            if isinstance(include, str):
                expected_target = _minimal_target_for_include(include)
                if expected_target is None:
                    problems.append(
                        f"{binding_where} include has no covered public target owner"
                    )
                elif item.get("target") != expected_target:
                    problems.append(
                        f"{binding_where}.target must be minimal owning target "
                        f"{expected_target}"
                    )
            if item.get("kind") not in BINDING_KINDS:
                problems.append(f"{binding_where}.kind is invalid")
        if (
            isinstance(key, str)
            and key in expected_bindings
            and binding_contracts != expected_bindings[key]
        ):
            problems.append(f"{where}.bindings must exactly match curated exports")

        descriptor = row.get("forge_descriptor")
        if descriptor is not None:
            if (
                not isinstance(descriptor, dict)
                or set(descriptor) != {"catalog", "node_key"}
                or descriptor.get("catalog") != "forge-catalog.json"
                or not isinstance(descriptor.get("node_key"), str)
                or not descriptor.get("node_key")
            ):
                problems.append(f"{where} has invalid forge_descriptor reference")
            elif descriptor.get("node_key") not in forge_keys:
                problems.append(
                    f"{where} references missing Forge descriptor "
                    f"{descriptor.get('node_key')!r}"
                )

        for path, field in _object_fields(row):
            if field in FORBIDDEN_NUMERIC_CONTRACT_FIELDS:
                problems.append(
                    f"{where}{path} duplicates Forge numeric contract field {field!r}"
                )
            if field in FORBIDDEN_RUNTIME_CONTROL_FIELDS:
                problems.append(
                    f"{where}{path} contains runtime control field {field!r}; "
                    "design capabilities and runtime control are separate contracts"
                )

    if [row.get("key") for row in rows if isinstance(row, dict)] != sorted(seen):
        problems.append("capabilities must be sorted by stable key")
    if seen != set(expected_rows):
        problems.append("capability keys must exactly match curated exports")

    replacement_edges: dict[str, str] = {}
    for row in rows:
        if not isinstance(row, dict):
            continue
        replacement = row.get("evolution", {}).get("replacement_key")
        key = row.get("key")
        if not isinstance(replacement, str) or not isinstance(key, str):
            continue
        if replacement == key:
            problems.append(f"{key} replacement_key may not reference itself")
        elif replacement not in seen:
            problems.append(f"{key} replacement_key does not name a live capability")
        else:
            replacement_edges[key] = replacement

    tombstones = doc.get("tombstones")
    tombstone_keys: set[str] = set()
    if isinstance(tombstones, list):
        for index, item in enumerate(tombstones):
            if not isinstance(item, dict):
                continue
            key = item.get("key")
            if isinstance(key, str):
                if key in seen:
                    problems.append(
                        f"capability tombstone overlaps a live key: {key}"
                    )
                if key in tombstone_keys:
                    problems.append(f"duplicate capability tombstone: {key}")
                tombstone_keys.add(key)
            if not _valid_digest(item.get("last_contract_digest")):
                problems.append(
                    f"tombstones[{index}].last_contract_digest is invalid"
                )
            removed_revision = item.get("removed_in_manifest_revision")
            if (
                isinstance(removed_revision, bool)
                or not isinstance(removed_revision, int)
                or removed_revision < 1
                or (isinstance(revision, int) and removed_revision > revision)
            ):
                problems.append(
                    f"tombstones[{index}].removed_in_manifest_revision is invalid"
                )
            if item.get("status") != "removed":
                problems.append(f"tombstones[{index}].status must be removed")
            introduced = item.get("introduced_in")
            deprecated = item.get("deprecated_in")
            last_version = item.get("last_contract_version")
            if not all(
                _valid_version(value)
                for value in (introduced, deprecated, last_version)
            ):
                problems.append(f"tombstones[{index}] lifecycle versions are invalid")
            elif not (
                _version_tuple(introduced)
                <= _version_tuple(deprecated)
                <= _version_tuple(last_version)
            ):
                problems.append(
                    f"tombstones[{index}] lifecycle versions must satisfy "
                    "introduced <= deprecated <= last_contract_version"
                )
            replacement = item.get("replacement_key")
            if replacement is not None:
                if replacement == key:
                    problems.append(f"{key} replacement_key may not reference itself")
                elif replacement not in seen:
                    problems.append(
                        f"{key} replacement_key does not name a live capability"
                    )
                elif isinstance(key, str):
                    replacement_edges[key] = replacement

    problems.extend(_replacement_cycle_problems(replacement_edges))

    actual_by_domain = {
        domain: sum(
            isinstance(row, dict) and row.get("domain") == domain for row in rows
        )
        for domain in sorted(DOMAINS)
    }
    counts = doc.get("counts")
    if not isinstance(counts, dict) or counts != {
        "total": len(rows),
        "by_domain": actual_by_domain,
    }:
        problems.append("counts must exactly match capabilities by domain")

    # Negative-fixture validation is already conclusive. Avoid rescanning the
    # repository's complete public surface and compatibility vocabulary for
    # every intentionally invalid document in the selftest corpus.
    if problems:
        return _deduplicate(problems)

    try:
        current_surface, surface_problems = build_surface(root)
        problems.extend(surface_problems)
        surface_schema_path = root / surface.SURFACE_SCHEMA_FILE
        if not surface_schema_path.is_file():
            problems.append(f"surface schema is missing: {surface_schema_path}")
        else:
            problems.extend(
                json_schema_lite.validate(
                    current_surface,
                    json.loads(surface_schema_path.read_text()),
                    "surface",
                )
            )
        expected_coverage = coverage_from_surface(current_surface, rows)
        if doc.get("coverage") != expected_coverage:
            problems.append("coverage must exactly match the reviewed public surface ledger")
    except (RuntimeError, json.JSONDecodeError) as error:
        problems.append(f"could not validate public surface coverage: {error}")

    compatibility = doc.get("compatibility")
    projection = (
        compatibility.get("signal_vocabulary")
        if isinstance(compatibility, dict)
        else None
    )
    if isinstance(projection, dict):
        if projection.get("entries") != legacy_signal_projection(root):
            problems.append(
                "compatibility signal vocabulary is stale against public signal headers"
            )
    return _deduplicate(problems)


def rendered(root: pathlib.Path | None = None) -> str:
    return json.dumps(document(root), indent=2, ensure_ascii=False) + "\n"


def _counter_problems(
    old_history: Any, entries: list[dict[str, Any]], previous: Any,
    previous_surface: Any, doc: dict[str, Any], surface_document: dict[str, Any],
) -> list[str]:
    """Evolution from the on-disk snapshot to the regenerated one.

    A branch leaves the counters alone, so changed material under an unchanged
    counter is pending, not an error; the bump that assigns a pending snapshot
    advances its counter by one with the material unchanged."""
    manifest_pending, surface_pending = pending_counters(
        history_document(entries), doc, surface_document)
    was_manifest_pending, was_surface_pending = pending_counters(
        old_history, previous, previous_surface)
    return evolution_problems(
        previous, doc, allow_unpublished_migration=False,
        unassigned=manifest_pending,
        assigning=was_manifest_pending and not manifest_pending,
    ) + surface_evolution_problems(
        previous_surface, surface_document, surface.SURFACE_SCHEMA,
        unassigned=surface_pending,
        assigning=was_surface_pending and not surface_pending,
    )


COUNTER_CONSTANTS = (("MANIFEST_REVISION", "manifest_revision"),
                     ("SURFACE_INVENTORY_VERSION", "inventory_version"))


def counter_status(root: pathlib.Path, doc: dict[str, Any],
                   surface_document: dict[str, Any], history: Any,
                   args: argparse.Namespace) -> int:
    """--status, --require-assigned and --assign-pending.

    A pending counter means the tree's capability material changed after the
    counter was last assigned; the next version-at-land SDK bump assigns it.
    A pending revision names no published contract, so nothing may be tagged
    from such a tree."""
    pending = pending_counters(history, doc, surface_document)
    values = (doc["manifest_revision"], surface_document["inventory_version"])
    report = {
        name: {"value": value, "state": "pending" if is_pending else "assigned"}
        for (_, name), value, is_pending in zip(COUNTER_CONSTANTS, values, pending)
    }
    if args.status:
        print(json.dumps(report, indent=2, sort_keys=True))
        return 0
    if args.require_assigned:
        if any(pending):
            names = [name for (_, name), is_pending in zip(COUNTER_CONSTANTS, pending)
                     if is_pending]
            print("agent-capabilities: PENDING: " + ", ".join(
                f"{name} {report[name]['value']} names changed material that no "
                "version-at-land bump has assigned yet" for name in names), file=sys.stderr)
            return 1
        print("agent-capabilities: every counter is assigned")
        return 0
    source = pathlib.Path(__file__).resolve()
    if not any(pending):
        if state_is_recorded(history, doc, surface_document):
            print("agent-capabilities: nothing pending to assign")
            return 0
        # An assigned state the history has not recorded (a hand-bumped
        # counter) blocks the next branch from leaving its counter alone.
        # --write records it; nothing is renumbered.
        print("agent-capabilities: nothing pending; recording the assigned state")
        return subprocess.run([sys.executable, str(source), "--write"], cwd=root,
                              env=_assignment_environment()).returncode
    text = source.read_text(encoding="utf-8")
    for (constant, _), value, is_pending in zip(COUNTER_CONSTANTS, values, pending):
        if is_pending:
            line = f"{constant} = {value}\n"
            if text.count(line) != 1:
                return _print_problems([f"cannot find `{line.strip()}` to assign"])
            text = text.replace(line, f"{constant} = {value + 1}\n")
    source.write_text(text, encoding="utf-8")
    # The constants are read at import, so the write runs in a fresh process.
    result = subprocess.run([sys.executable, str(source), "--write"], cwd=root,
                            env=_assignment_environment())
    return result.returncode


def _assignment_environment() -> dict[str, str]:
    """Assign against the commit being assigned, not a CI event's base.

    An assignment is the base's own material with its pending counters
    advanced, so the protected base for that write is HEAD. On a push event
    the default resolution would pick the pre-push commit instead, and the
    single-writer rule would refuse the bump's own entry."""
    return {**os.environ, "PULP_AGENT_CAPABILITY_BASE_REF": "HEAD"}


def main() -> int:
    parser = argparse.ArgumentParser(description="Pulp installed agent capabilities")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--json", action="store_true", help="emit the consumer manifest")
    mode.add_argument("--check", action="store_true", help="validate all generated artifacts")
    mode.add_argument("--write", action="store_true", help="regenerate checked artifacts")
    mode.add_argument("--validate", metavar="PATH", help="validate a manifest fixture")
    mode.add_argument(
        "--status", action="store_true",
        help="report each counter as assigned or pending (JSON)")
    mode.add_argument(
        "--require-assigned", action="store_true",
        help="exit 1 when a counter is pending assignment (the release tag guard)")
    mode.add_argument(
        "--assign-pending", action="store_true",
        help="advance each pending counter by one and --write (the version-at-land bump)")
    mode.add_argument(
        "--accept-fingerprint", nargs="+", metavar="INCLUDE",
        help="record the current digest of each named binding header as reviewed")
    mode.add_argument(
        "--migrate-fingerprints", action="store_true",
        help="move catalog header_fingerprint= literals into their fragments")
    mode.add_argument(
        "--bootstrap-surface",
        action="store_true",
        help=argparse.SUPPRESS,
    )
    parser.add_argument("--snapshot", type=pathlib.Path, help=argparse.SUPPRESS)
    parser.add_argument(
        "--migrate-unpublished-v1", action="store_true", help=argparse.SUPPRESS
    )
    args = parser.parse_args()
    root = repo_root()
    snapshot = args.snapshot or root / SNAPSHOT
    fixture = root / COMPILE_FIXTURE
    transaction_path = root / WRITE_TRANSACTION_FILE
    legacy_files, fragment_dirs = store.generated_roots(root)

    # A prior --write may have stopped after replacing only some members of the
    # coupled generated set. Finish that exact journal before reading any member
    # as the "previous" contract, or history could preserve a hybrid state.
    if args.write:
        recover_transaction(
            transaction_path,
            (snapshot, fixture, *legacy_files),
            root=root,
            allowed_directories=fragment_dirs,
        )

    if args.migrate_fingerprints:
        return migrate_fingerprints(root)
    if args.accept_fingerprint:
        return accept_fingerprints(root, args.accept_fingerprint)

    if args.bootstrap_surface:
        path = root / surface.LEGACY_BASELINE
        if path.exists():
            print(
                f"agent-capabilities: INVALID: frozen baseline already exists: {path}",
                file=sys.stderr,
            )
            return 1
        baseline = surface.baseline_document(
            root, set(fingerprint_store.binding_includes(EXPORTS))
        )
        problems = surface.validate_baseline(baseline)
        if problems:
            return _print_problems(problems)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(surface.rendered(baseline))
        print(
            f"agent-capabilities: bootstrapped frozen baseline with "
            f"{baseline['frozen_count']} headers"
        )
        return 0

    if args.migrate_unpublished_v1 and not args.write:
        return _print_problems(["--migrate-unpublished-v1 requires --write"])

    if args.validate:
        try:
            fixture = json.loads(pathlib.Path(args.validate).read_text())
        except (OSError, json.JSONDecodeError) as error:
            return _print_problems([f"could not read fixture: {error}"])
        return _print_problems(validate(fixture, root), success_message=None)

    try:
        doc = document(root)
        surface_document, surface_problems = build_surface(root)
    except (RuntimeError, json.JSONDecodeError) as error:
        return _print_problems([str(error)])
    problems = validate(doc, root) + surface_problems
    if problems:
        return _print_problems(problems)

    output = json.dumps(doc, indent=2, ensure_ascii=False) + "\n"
    if args.json:
        sys.stdout.write(output)
        return 0
    if args.status or args.require_assigned or args.assign_pending:
        return counter_status(root, doc, surface_document, store.load_history(root), args)
    if args.write:
        previous = _load_optional_json(snapshot)
        previous_surface = store.load_surface(root)
        base_ref = os.environ.get("PULP_AGENT_CAPABILITY_BASE_REF", "origin/main")
        comparison = (
            _resolve_protected_comparison(root, base_ref)
            if (root / ".git").exists() else None
        )
        protected_tip = comparison.comparison_anchor if comparison else None
        initial_bootstrap = bool(
            protected_tip and _git_json(root, protected_tip, SNAPSHOT) is None
        )
        problems: list[str] = []
        if args.migrate_unpublished_v1:
            if not initial_bootstrap:
                problems.extend(
                    evolution_problems(previous, doc, allow_unpublished_migration=True))
                problems.extend(
                    surface_evolution_problems(
                        previous_surface, surface_document, surface.SURFACE_SCHEMA))
            if problems:
                return _print_problems(problems)
        history = store.load_history(root)
        # A bootstrap or unpublished migration replaces the history outright;
        # any other write must be able to read the history it appends to.
        if not (initial_bootstrap or args.migrate_unpublished_v1):
            problems.extend(stored_history_problems(history))
            if problems:
                return _print_problems(problems)
        try:
            entries = updated_history_entries(
                history,
                previous,
                previous_surface,
                doc,
                surface_document,
                initial_bootstrap=initial_bootstrap,
                migrate_unpublished=args.migrate_unpublished_v1,
            )
            if not args.migrate_unpublished_v1:
                problems.extend(_counter_problems(
                    history, entries, previous, previous_surface, doc, surface_document))
            if problems:
                return _print_problems(problems)
            history = history_document(entries)
        except HistoryFormatError as error:
            return _print_problems([str(error)])
        problems = history_problems(history, doc, surface_document)
        problems.extend(
            protected_base_problems(
                root, history, doc, surface_document, comparison
            )
        )
        if problems:
            return _print_problems(problems)
        try:
            fragment_writes, fragment_removals = store.outputs(
                root, surface_document, history, current_fingerprints(root))
        except store.StoreError as error:
            return _print_problems([str(error)])
        write_transaction(
            {snapshot: output, fixture: compile_fixture(), **fragment_writes},
            transaction_path,
            root=root,
            removals=fragment_removals,
            allowed_directories=fragment_dirs,
        )
        print(
            f"agent-capabilities: wrote {SNAPSHOT}, {COMPILE_FIXTURE}, and "
            f"{len(fragment_writes)} fragment(s) under {store.SURFACE_DIR}/, "
            f"{store.HISTORY_DIR}/ and {store.FINGERPRINT_DIR}/; removed "
            f"{len(fragment_removals)} ({len(doc['capabilities'])} capabilities)"
        )
        if comparison is not None:
            print("agent-capabilities: comparison receipt=" +
                  history_receipt(comparison))
        return 0
    if args.check:
        stale: list[str] = []
        if transaction_path.exists():
            stale.append(
                f"pending interrupted write transaction: {WRITE_TRANSACTION_FILE}; "
                "rerun --write to recover it"
            )
        if not snapshot.exists() or snapshot.read_text() != output:
            stale.append(f"{snapshot} differs from curated exports")
        if not fixture.exists() or fixture.read_text() != compile_fixture():
            stale.append(f"{COMPILE_FIXTURE} differs from typed bindings")
        history = store.load_history(root)
        base_ref = os.environ.get("PULP_AGENT_CAPABILITY_BASE_REF", "origin/main")
        comparison = (
            _resolve_protected_comparison(root, base_ref)
            if (root / ".git").exists() else None
        )
        history_issues = history_problems(history, doc, surface_document)
        history_issues.extend(store.layout_problems(
            root, surface_document, history, current_fingerprints(root)))
        if isinstance(history, dict):
            history_issues.extend(
                protected_base_problems(
                    root, history, doc, surface_document, comparison
                )
            )
        stale.extend(history_issues)
        if stale:
            for item in stale:
                print(f"agent-capabilities: STALE: {item}", file=sys.stderr)
            return 1
        print(
            f"agent-capabilities: fresh; {len(doc['capabilities'])} keys and "
            f"{len(surface_document['headers'])} public headers checked"
        )
        if comparison is not None:
            print("agent-capabilities: comparison receipt=" +
                  history_receipt(comparison))
        return 0

    print("Pulp agent capability manifest")
    print(f"  schema        {SCHEMA} minor {SCHEMA_MINOR}")
    print(f"  revision      {MANIFEST_REVISION}")
    print(f"  capabilities  {len(doc['capabilities'])}")
    print(f"  coverage      {doc['coverage']['state']} (absence means unknown)")
    for domain, count in doc["counts"]["by_domain"].items():
        if count:
            print(f"  {domain:<12} {count}")
    return 0


def _object_fields(value: Any, path: str = "") -> list[tuple[str, str]]:
    fields: list[tuple[str, str]] = []
    if isinstance(value, dict):
        for key, item in value.items():
            child = f"{path}.{key}"
            fields.append((child, key))
            fields.extend(_object_fields(item, child))
    elif isinstance(value, list):
        for index, item in enumerate(value):
            fields.extend(_object_fields(item, f"{path}[{index}]"))
    return fields


def _valid_digest(value: Any) -> bool:
    return bool(
        isinstance(value, str)
        and re.fullmatch(r"sha256:[0-9a-f]{64}", value)
    )


def _valid_version(value: Any, *, minimum_major: int = 0) -> bool:
    return bool(
        isinstance(value, dict)
        and set(value) == {"major", "minor"}
        and isinstance(value.get("major"), int)
        and not isinstance(value.get("major"), bool)
        and value["major"] >= minimum_major
        and isinstance(value.get("minor"), int)
        and not isinstance(value.get("minor"), bool)
        and value["minor"] >= 0
    )


def _minimal_target_for_include(include: str) -> str | None:
    return REVIEWED_MINIMAL_TARGETS.get(include)


def _version_tuple(value: dict[str, Any]) -> tuple[int, int]:
    return value["major"], value["minor"]


def _replacement_cycle_problems(edges: dict[str, str]) -> list[str]:
    problems: list[str] = []
    for start in sorted(edges):
        path: list[str] = []
        seen: set[str] = set()
        current = start
        while current in edges:
            if current in seen:
                cycle = path[path.index(current) :] + [current]
                problems.append("replacement_key cycle: " + " -> ".join(cycle))
                break
            seen.add(current)
            path.append(current)
            current = edges[current]
    return _deduplicate(problems)


def _binding_contract(item: dict[str, Any]) -> tuple[Any, ...]:
    return (
        _identity_value(item.get("role")),
        _identity_value(item.get("kind")),
        _identity_value(item.get("include")),
        _identity_value(item.get("qualified_name")),
        _identity_value(item.get("target")),
        _identity_value(item.get("availability")),
    )


def _identity_value(value: Any) -> str:
    return json.dumps(
        value, sort_keys=True, separators=(",", ":"), ensure_ascii=True
    )


def _deduplicate(problems: list[str]) -> list[str]:
    return list(dict.fromkeys(problems))


def _load_optional_json(path: pathlib.Path) -> Any:
    if not path.is_file():
        return None
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (json.JSONDecodeError, RecursionError) as error:
        return {"_invalid": str(error) or type(error).__name__}


def current_fingerprints(root: pathlib.Path) -> dict[str, str]:
    """The reviewed fingerprints a write keeps: one per header a binding names."""
    named = set(fingerprint_store.binding_includes(EXPORTS))
    return {include: value for include, value in reviewed_fingerprints(root).items()
            if include in named}


def _binding_header(root: pathlib.Path, include: str) -> pathlib.Path | None:
    matches = list((root / "core").glob(f"*/include/{include}"))
    return matches[0] if len(matches) == 1 else None


def accept_fingerprints(root: pathlib.Path, includes: list[str]) -> int:
    """--accept-fingerprint: record each named header's current digest as reviewed.

    This is the one writer of a fingerprint fragment, and it only acts on the
    headers named on its command line, so every recorded digest is a decision
    someone made about one header."""
    named = set(fingerprint_store.binding_includes(EXPORTS))
    problems: list[str] = []
    try:
        reviewed = reviewed_fingerprints(root)
    except RuntimeError as error:
        return _print_problems([str(error)])
    headers: dict[str, pathlib.Path] = {}
    for include in includes:
        if include not in named:
            problems.append(f"no capability binding names {include}; add the binding first")
            continue
        header = _binding_header(root, include)
        if header is None:
            problems.append(f"binding header {include} must resolve exactly once under core/*/include")
            continue
        headers[include] = header
    if problems:
        # Nothing is recorded unless every named header can be.
        return _print_problems(problems)
    for include, header in headers.items():
        value = surface.file_fingerprint(header)
        path = root / store.fingerprint_path(include)
        previous = reviewed.get(include)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(store.fingerprint_text(include, value), encoding="utf-8")
        state = "unchanged" if previous == value else f"was {previous}" if previous else "new"
        print(f"agent-capabilities: {store.fingerprint_path(include)} = {value} ({state})")
    print("agent-capabilities: rerun --write to refresh the generated records")
    return 0


def migrate_fingerprints(root: pathlib.Path) -> int:
    """--migrate-fingerprints: move catalog literals into their fragments.

    A catalog row written for the old layout passes `header_fingerprint=` to
    `binding()`. This rewrites the catalog without those arguments and writes
    each value to its header's fragment, refusing any disagreement."""
    try:
        reviewed = reviewed_fingerprints(root)
    except RuntimeError as error:
        return _print_problems([str(error)])
    rewritten, merged, problems = fingerprint_store.migrate_catalog_literals(root, reviewed)
    if problems:
        return _print_problems(problems)
    added = {include: value for include, value in merged.items() if include not in reviewed}
    for path, text in rewritten.items():
        path.write_text(text, encoding="utf-8")
    for include, value in sorted(added.items()):
        target = root / store.fingerprint_path(include)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(store.fingerprint_text(include, value), encoding="utf-8")
    print(f"agent-capabilities: moved literals out of {len(rewritten)} catalog module(s); "
          f"wrote {len(added)} fingerprint fragment(s) under {store.FINGERPRINT_DIR}/")
    return 0








def _print_problems(
    problems: list[str], success_message: str | None = "agent-capabilities: valid"
) -> int:
    for problem in _deduplicate(problems):
        print(f"agent-capabilities: INVALID: {problem}", file=sys.stderr)
    if problems:
        return 1
    if success_message:
        print(success_message)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
