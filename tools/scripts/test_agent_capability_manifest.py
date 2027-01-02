#!/usr/bin/env python3
"""Negative, evolution, surface, and compatibility contract tests."""
from __future__ import annotations

import copy
import importlib.util
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
from typing import Any

import agent_capability_manifest as manifest
import agent_capability_history as capability_history
from agent_capability_registry import REVIEWED_MINIMAL_TARGETS
import agent_capability_store as capability_store
import agent_capability_surface as surface
import agent_capability_transaction as transaction
import json_schema_lite


ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools/scripts/agent_capability_manifest.py"


def load_authority_navigation_module():
    path = ROOT / "tools/scripts/authority_navigation.py"
    spec = importlib.util.spec_from_file_location("pulp_authority_navigation", path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_installed_sdk_test_module():
    path = ROOT / "tools/scripts/test_agent_capability_installed_sdk.py"
    spec = importlib.util.spec_from_file_location("pulp_installed_sdk_test", path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(TOOL), *args],
        cwd=ROOT,
        text=True,
        capture_output=True,
    )


def expect_validation_failure(document: dict, needle: str) -> None:
    with tempfile.TemporaryDirectory(prefix="pulp-agent-capability-fixture-") as temp:
        path = pathlib.Path(temp) / "fixture.json"
        path.write_text(json.dumps(document, indent=2) + "\n")
        result = run("--validate", str(path))
    assert result.returncode != 0, f"fixture unexpectedly passed: {needle}"
    assert needle in result.stderr, f"expected {needle!r} in {result.stderr!r}"


def expect_schema_failure(document: dict, needle: str) -> None:
    schema = json.loads((ROOT / manifest.MANIFEST_SCHEMA_FILE).read_text())
    problems = json_schema_lite.validate(document, schema)
    assert problems, "fixture unexpectedly passed the public schema"
    assert needle in "\n".join(problems), problems


def refresh_digest(row: dict) -> None:
    row["contract_digest"] = surface.canonical_digest(manifest.contract_payload(row))


def expect_problem(problems: list[str], needle: str) -> None:
    joined = "\n".join(problems)
    assert needle in joined, f"expected {needle!r} in {joined!r}"


def exercise_authority_navigation() -> int:
    authority = load_authority_navigation_module()
    canonical = json.loads(authority.REGISTRY.read_text())
    schema = json.loads(authority.SCHEMA.read_text())
    assert authority.validate_document(canonical, schema, ROOT) == []
    assert authority.load_and_validate() == canonical
    checks = 2

    unsorted = copy.deepcopy(canonical)
    unsorted["authorities"][0], unsorted["authorities"][1] = (
        unsorted["authorities"][1],
        unsorted["authorities"][0],
    )
    expect_problem(
        authority.validate_document(unsorted, schema, ROOT),
        "authority rows must be bytewise sorted by id",
    )
    checks += 1

    duplicate_alias = copy.deepcopy(canonical)
    duplicate_alias["authorities"][1]["aliases"][0] = canonical["authorities"][0][
        "aliases"
    ][0]
    duplicate_alias["authorities"][1]["aliases"].sort()
    expect_problem(
        authority.validate_document(duplicate_alias, schema, ROOT),
        "is claimed by both",
    )
    checks += 1

    recursive_route = copy.deepcopy(canonical)
    recursive_route["authorities"][0]["query_or_validator"]["source"] = (
        "pulp authority query agent-capabilities"
    )
    expect_problem(
        authority.validate_document(recursive_route, schema, ROOT),
        "must route to a native authority",
    )
    checks += 1

    missing_native = copy.deepcopy(canonical)
    missing_native["authorities"][0]["source_location"] = "docs/status/not-present.json"
    expect_problem(
        authority.validate_document(missing_native, schema, ROOT),
        "source_location does not exist",
    )
    checks += 1

    missing_route = copy.deepcopy(canonical)
    missing_route["authorities"].pop()
    expect_problem(
        authority.validate_document(missing_route, schema, ROOT),
        "exactly the finite v1 authority ids",
    )
    checks += 1

    discover_live_instance = copy.deepcopy(canonical)
    live_control = next(
        row for row in discover_live_instance["authorities"] if row["id"] == "live-control"
    )
    live_control["query_or_validator"]["installed"] = (
        "pulp control instances && pulp control status "
        "--instance <caller-supplied-exact-instance-id> --json"
    )
    expect_problem(
        authority.validate_document(discover_live_instance, schema, ROOT),
        "must equal the exact caller-supplied-instance query",
    )
    checks += 1

    extra_row = copy.deepcopy(canonical)
    extra = copy.deepcopy(extra_row["authorities"][-1])
    extra["id"] = "unexpected-authority"
    extra["aliases"] = ["unexpected"]
    extra_row["authorities"].append(extra)
    expect_problem(
        authority.validate_document(extra_row, schema, ROOT),
        "exactly the finite v1 authority ids",
    )
    checks += 1

    unsorted_aliases = copy.deepcopy(canonical)
    row_with_aliases = next(
        row for row in unsorted_aliases["authorities"] if len(row["aliases"]) > 1
    )
    row_with_aliases["aliases"].reverse()
    expect_problem(
        authority.validate_document(unsorted_aliases, schema, ROOT),
        "aliases must be bytewise sorted",
    )
    checks += 1

    forbidden_field = copy.deepcopy(canonical)
    forbidden_field["authorities"][0]["operations"] = ["query"]
    expect_problem(
        authority.validate_document(forbidden_field, schema, ROOT),
        "operations",
    )
    checks += 1

    installed_dsp_admission = copy.deepcopy(canonical)
    dsp_admission = next(
        row
        for row in installed_dsp_admission["authorities"]
        if row["id"] == "dsp-survey-admission"
    )
    dsp_admission["installed_location"] = "share/pulp/dsp-survey.json"
    dsp_admission["query_or_validator"]["installed"] = "pulp dsp-survey validate"
    expect_problem(
        authority.validate_document(installed_dsp_admission, schema, ROOT),
        "must remain source-only",
    )
    checks += 1

    installed_test = load_installed_sdk_test_module()
    with tempfile.TemporaryDirectory(prefix="pulp-installed-authority-fixture-") as temp:
        prefix = pathlib.Path(temp)
        shared = prefix / "share/pulp"
        shared.mkdir(parents=True)
        shutil.copy2(authority.REGISTRY, shared / authority.REGISTRY.name)
        shutil.copy2(authority.SCHEMA, shared / authority.SCHEMA.name)
        assert installed_test.load_installed_authority_registry(prefix) == canonical
        (shared / authority.REGISTRY.name).write_text(
            json.dumps(installed_dsp_admission, indent=2) + "\n"
        )
        try:
            installed_test.load_installed_authority_registry(prefix)
        except RuntimeError as exc:
            assert "must remain source-only" in str(exc)
        else:
            raise AssertionError("installed semantic mutation unexpectedly passed")
        permissive = copy.deepcopy(canonical)
        permissive["$schema"] = "permissive.json"
        (shared / authority.REGISTRY.name).write_text(
            json.dumps(permissive, indent=2) + "\n"
        )
        (shared / "permissive.json").write_text("{}\n")
        try:
            installed_test.load_installed_authority_registry(prefix)
        except RuntimeError as exc:
            assert "installed relative schema" in str(exc)
        else:
            raise AssertionError("registry-selected permissive schema unexpectedly passed")
    checks += 3
    return checks


def exercise_manifest_mutations(canonical: dict) -> int:
    checks = 0

    assert manifest._minimal_target_for_include("pulp/signal/fft_backend.hpp") == (
        "Pulp::signal-fft-backend"
    )
    checks += 1
    assert manifest._minimal_target_for_include("pulp/signal/modal_spec.hpp") == (
        "Pulp::signal-modal-spec"
    )
    checks += 1
    assert manifest._minimal_target_for_include("pulp/signal/future_source_api.hpp") is None
    checks += 1

    duplicate = copy.deepcopy(canonical)
    duplicate["capabilities"].append(copy.deepcopy(duplicate["capabilities"][0]))
    expect_validation_failure(duplicate, "duplicate capability key")
    checks += 1

    missing_binding = copy.deepcopy(canonical)
    missing_binding["capabilities"][0]["bindings"][0]["qualified_name"] += "Missing"
    refresh_digest(missing_binding["capabilities"][0])
    expect_validation_failure(missing_binding, "outside curated exports")
    checks += 1

    omitted_binding = copy.deepcopy(canonical)
    swing = next(
        row for row in omitted_binding["capabilities"] if row["key"] == "timebase.swing"
    )
    swing["bindings"].pop()
    refresh_digest(swing)
    expect_validation_failure(omitted_binding, "bindings must exactly match curated exports")
    checks += 1

    omitted_capability = copy.deepcopy(canonical)
    omitted_capability["capabilities"].pop()
    expect_validation_failure(
        omitted_capability, "capability keys must exactly match curated exports"
    )
    checks += 1

    missing_descriptor = copy.deepcopy(canonical)
    saturator = next(
        row for row in missing_descriptor["capabilities"] if row["key"] == "signal.saturator"
    )
    saturator["forge_descriptor"]["node_key"] = "not-a-node"
    refresh_digest(saturator)
    expect_validation_failure(missing_descriptor, "references missing Forge descriptor")
    checks += 1

    wrong_type = copy.deepcopy(canonical)
    wrong_type["capabilities"][0]["summary"] = 42
    expect_validation_failure(wrong_type, "expected type string")
    checks += 1

    wrong_key_type = copy.deepcopy(canonical)
    wrong_key_type["capabilities"][0]["key"] = []
    refresh_digest(wrong_key_type["capabilities"][0])
    expect_validation_failure(wrong_key_type, "expected type string")
    checks += 1

    nested_wrong_type = copy.deepcopy(canonical)
    nested_wrong_type["capabilities"][0]["units"] = ["frames", 4]
    expect_validation_failure(nested_wrong_type, "expected type string")
    checks += 1

    count_drift = copy.deepcopy(canonical)
    count_drift["counts"]["total"] += 1
    expect_validation_failure(count_drift, "counts must exactly match")
    checks += 1

    unknown_field = copy.deepcopy(canonical)
    unknown_field["capabilities"][0]["schedulling"] = "typo"
    expect_validation_failure(unknown_field, "unexpected property 'schedulling'")
    checks += 1

    runtime_control = copy.deepcopy(canonical)
    runtime_control["capabilities"][0]["operation_id"] = "runtime-op"
    expect_validation_failure(runtime_control, "contains runtime control field 'operation_id'")
    checks += 1

    numeric_contract = copy.deepcopy(canonical)
    numeric_contract["capabilities"][0]["min"] = 0
    expect_validation_failure(numeric_contract, "duplicates Forge numeric contract field 'min'")
    checks += 1

    wrong_digest = copy.deepcopy(canonical)
    wrong_digest["capabilities"][0]["contract_digest"] = "sha256:" + "0" * 64
    expect_validation_failure(wrong_digest, "contract_digest does not match")
    checks += 1

    missing_determinism = copy.deepcopy(canonical)
    missing_determinism["capabilities"][0].pop("determinism")
    refresh_digest(missing_determinism["capabilities"][0])
    expect_schema_failure(missing_determinism, "oneOf")
    expect_validation_failure(
        missing_determinism,
        "requires determinism because the manifest requires determinism-contract-v1",
    )
    checks += 2

    invalid_determinism = copy.deepcopy(canonical)
    invalid_determinism["capabilities"][0]["determinism"]["repeatability"] = "usually"
    refresh_digest(invalid_determinism["capabilities"][0])
    expect_schema_failure(invalid_determinism, "is not one of")
    checks += 1

    legacy_minor_zero = copy.deepcopy(canonical)
    legacy_minor_zero["schema_minor"] = 0
    legacy_minor_zero["required_features"].remove("determinism-contract-v1")
    for row in legacy_minor_zero["capabilities"]:
        row.pop("determinism")
        refresh_digest(row)
    schema = json.loads((ROOT / manifest.MANIFEST_SCHEMA_FILE).read_text())
    assert not json_schema_lite.validate(legacy_minor_zero, schema)
    expect_validation_failure(legacy_minor_zero, "schema_minor must be exactly 1")
    checks += 2

    mismatched_minor_feature = copy.deepcopy(legacy_minor_zero)
    mismatched_minor_feature["required_features"].append("determinism-contract-v1")
    expect_schema_failure(mismatched_minor_feature, "oneOf")
    checks += 1

    unknown_required_feature = copy.deepcopy(canonical)
    unknown_required_feature["required_features"].append("future-contract-v99")
    expect_validation_failure(
        unknown_required_feature, "required_features must be the sorted supported feature set"
    )
    checks += 1

    malformed_required_features = copy.deepcopy(canonical)
    malformed_required_features["required_features"] = None
    expect_validation_failure(malformed_required_features, "expected type array")
    checks += 1

    wrong_absence = copy.deepcopy(canonical)
    wrong_absence["coverage"]["absence_semantics"] = "unsupported"
    expect_validation_failure(wrong_absence, "expected const 'unknown'")
    checks += 1

    negative_version = copy.deepcopy(canonical)
    negative_version["capabilities"][0]["contract_version"]["minor"] = -1
    expect_validation_failure(negative_version, "less than minimum 0")
    checks += 1

    negative_lifecycle = copy.deepcopy(canonical)
    negative_lifecycle["capabilities"][0]["evolution"]["introduced_in"]["major"] = -1
    refresh_digest(negative_lifecycle["capabilities"][0])
    expect_validation_failure(negative_lifecycle, "introduced_in is invalid")
    checks += 1

    deprecated_missing_fields = copy.deepcopy(canonical)
    row = deprecated_missing_fields["capabilities"][0]
    row["status"] = "deprecated"
    row["evolution"]["state"] = "deprecated"
    expect_schema_failure(deprecated_missing_fields, "oneOf")
    checks += 1

    active_with_deprecated_fields = copy.deepcopy(canonical)
    row = active_with_deprecated_fields["capabilities"][0]
    row["evolution"]["deprecated_in"] = {"major": 1, "minor": 0}
    row["evolution"]["replacement_key"] = None
    expect_schema_failure(active_with_deprecated_fields, "oneOf")
    checks += 1

    schema_status_mismatch = copy.deepcopy(canonical)
    schema_status_mismatch["capabilities"][0]["status"] = "deprecated"
    expect_schema_failure(schema_status_mismatch, "oneOf")
    checks += 1

    status_mismatch = copy.deepcopy(canonical)
    row = status_mismatch["capabilities"][0]
    row["evolution"] = {
        "state": "deprecated",
        "introduced_in": {"major": 1, "minor": 0},
        "deprecated_in": {"major": 1, "minor": 0},
        "replacement_key": status_mismatch["capabilities"][1]["key"],
    }
    refresh_digest(row)
    expect_validation_failure(status_mismatch, "requires deprecated status")
    checks += 1

    missing_replacement = copy.deepcopy(canonical)
    row = missing_replacement["capabilities"][0]
    row["status"] = "deprecated"
    row["evolution"] = {
        "state": "deprecated",
        "introduced_in": {"major": 1, "minor": 0},
        "deprecated_in": {"major": 1, "minor": 0},
        "replacement_key": "audio.does-not-exist",
    }
    refresh_digest(row)
    expect_validation_failure(missing_replacement, "does not name a live capability")
    checks += 1

    self_replacement = copy.deepcopy(canonical)
    row = self_replacement["capabilities"][0]
    row["status"] = "deprecated"
    row["evolution"] = {
        "state": "deprecated",
        "introduced_in": {"major": 1, "minor": 0},
        "deprecated_in": {"major": 1, "minor": 0},
        "replacement_key": row["key"],
    }
    refresh_digest(row)
    expect_validation_failure(self_replacement, "may not reference itself")
    checks += 1

    cycle = copy.deepcopy(canonical)
    first, second = cycle["capabilities"][:2]
    for row, replacement in ((first, second["key"]), (second, first["key"])):
        row["status"] = "deprecated"
        row["evolution"] = {
            "state": "deprecated",
            "introduced_in": {"major": 1, "minor": 0},
            "deprecated_in": {"major": 1, "minor": 0},
            "replacement_key": replacement,
        }
        refresh_digest(row)
    expect_validation_failure(cycle, "replacement_key cycle")
    checks += 1

    wrong_target = copy.deepcopy(canonical)
    wrong_target["capabilities"][0]["bindings"][0]["target"] = "Pulp::platform"
    refresh_digest(wrong_target["capabilities"][0])
    expect_validation_failure(wrong_target, "target must be minimal owning target")
    checks += 1

    reversed_lifecycle = copy.deepcopy(canonical)
    row = reversed_lifecycle["capabilities"][0]
    row["evolution"]["introduced_in"] = {"major": 2, "minor": 0}
    refresh_digest(row)
    expect_validation_failure(reversed_lifecycle, "introduced_in exceeds contract_version")
    checks += 1

    wrong_removed_status = copy.deepcopy(canonical)
    wrong_removed_status["tombstones"].append({
        "key": "audio.removed-example",
        "last_contract_version": {"major": 1, "minor": 0},
        "last_contract_digest": "sha256:" + "0" * 64,
        "status": "deprecated",
        "introduced_in": {"major": 1, "minor": 0},
        "deprecated_in": {"major": 1, "minor": 0},
        "removed_in_manifest_revision": 1,
        "reason": "Synthetic tombstone proves removed status is schema-enforced.",
        "replacement_key": None,
    })
    expect_validation_failure(wrong_removed_status, "expected const 'removed'")
    checks += 1

    held_probes = manifest.EXPORTS[0].pop("_link_probes")
    try:
        expect_problem(
            manifest.validate(canonical, ROOT),
            "requires operational installed-consumer probes",
        )
    finally:
        manifest.EXPORTS[0]["_link_probes"] = held_probes
    checks += 1

    held_probes = manifest.EXPORTS[0]["_link_probes"]
    manifest.EXPORTS[0]["_link_probes"] = [{
        "role": "entrypoint",
        "binding": "not::advertised",
        "operation": "construct",
        "arguments": "",
    }]
    try:
        expect_problem(
            manifest.validate(canonical, ROOT),
            "must name an advertised binding",
        )
    finally:
        manifest.EXPORTS[0]["_link_probes"] = held_probes
    checks += 1

    role_distinct_duplicate = copy.deepcopy(manifest.EXPORTS[0])
    duplicate_binding = copy.deepcopy(role_distinct_duplicate["bindings"][0])
    duplicate_binding["role"] = "alternate-entrypoint"
    role_distinct_duplicate["bindings"].append(duplicate_binding)
    expect_problem(
        manifest._link_probe_problems(role_distinct_duplicate),
        f"alternate-entrypoint:{duplicate_binding['qualified_name']}",
    )
    checks += 1

    swing = next(row for row in manifest.EXPORTS if row["key"] == "timebase.swing")
    held_probes = swing["_link_probes"]
    swing["_link_probes"] = held_probes[:-1]
    try:
        expect_problem(
            manifest.validate(canonical, ROOT),
            "advertised bindings lack operational probes",
        )
    finally:
        swing["_link_probes"] = held_probes
    checks += 1

    tempo_map = next(
        row for row in manifest.EXPORTS if row["key"] == "timebase.tempo-map"
    )
    member_probe = next(
        probe
        for probe in tempo_map["_link_probes"]
        if probe["operation"] == "member_function_call"
    )
    rendered_member_probe = manifest._render_link_probe(member_probe, 0)
    assert ".ticks_to_samples(" in rendered_member_probe
    assert member_probe["object"] in rendered_member_probe
    checks += 1

    malformed_member_probe = copy.deepcopy(tempo_map)
    malformed_member_probe["_link_probes"][2].pop("object")
    expect_problem(
        manifest._link_probe_problems(malformed_member_probe),
        "fields are not exact for 'member_function_call'",
    )
    checks += 1

    pattern_development = next(
        row for row in manifest.EXPORTS if row["key"] == "music.pattern-development"
    )
    rendered_pattern_probes = manifest.render_link_probes(pattern_development)
    assert len(rendered_pattern_probes) == len(pattern_development["bindings"])
    for operation in (
        "make_pattern_event_id",
        "pattern_set<64>",
        "select_pattern_density<64>",
        "apply_regional_fill<64>",
        "morph_patterns<64>",
    ):
        assert any(operation in probe for probe in rendered_pattern_probes)
    checks += 1

    missing_pattern_probe = copy.deepcopy(pattern_development)
    missing_pattern_probe["_link_probes"] = missing_pattern_probe["_link_probes"][:-1]
    expect_problem(
        manifest._link_probe_problems(missing_pattern_probe),
        "advertised bindings lack operational probes",
    )
    checks += 1

    return checks


def exercise_evolution(canonical: dict) -> int:
    checks = 0

    changed = copy.deepcopy(canonical)
    changed["manifest_revision"] += 1
    changed["capabilities"][0]["scheduling"] = "changed-contract"
    refresh_digest(changed["capabilities"][0])
    expect_problem(
        manifest.evolution_problems(
            canonical, changed, allow_unpublished_migration=False
        ),
        "changed without a contract_version increase",
    )
    checks += 1

    bootstrap_history = capability_history.history_document([
        capability_history.history_entry(canonical, manifest.build_surface(ROOT)[0])
    ])
    evolved_surface = copy.deepcopy(manifest.build_surface(ROOT)[0])
    evolved_surface["inventory_version"] += 1
    evolved_surface["headers"][0]["fingerprint"] = "sha256:" + "a" * 64
    entries = capability_history.updated_history_entries(
        bootstrap_history,
        canonical,
        manifest.build_surface(ROOT)[0],
        canonical,
        evolved_surface,
        initial_bootstrap=True,
        migrate_unpublished=False,
    )
    assert entries == [capability_history.history_entry(canonical, evolved_surface)]
    checks += 1

    # Past the bootstrap, an assigned state is recorded exactly once: the
    # history's last entry is the state a branch starts from, so a change
    # under the same counter is pending. A refresh on a RECORDED base appends
    # nothing.
    base_surface = manifest.build_surface(ROOT)[0]
    base_entry = capability_history.history_entry(canonical, base_surface)
    recorded = capability_history.history_document([base_entry])
    refreshed_surface = copy.deepcopy(base_surface)
    refreshed_surface["headers"][0]["fingerprint"] = "sha256:" + "b" * 64
    unmoved = capability_history.updated_history_entries(
        recorded,
        canonical,
        base_surface,
        canonical,
        refreshed_surface,
        initial_bootstrap=False,
        migrate_unpublished=False,
    )
    assert unmoved == capability_history.history_entries(recorded), "a refresh on a recorded base appended"
    assert capability_history.pending_counters(
        capability_history.history_document(unmoved), canonical, refreshed_surface
    ) == (False, True)
    checks += 1

    # A base whose assigned state predates the invariant (a hand-bumped
    # counter the history never recorded) is recorded by the first refresh,
    # and the refresh is then pending rather than an error.
    older_surface = copy.deepcopy(base_surface)
    older_surface["inventory_version"] -= 1
    published = capability_history.history_document([
        capability_history.history_entry(canonical, older_surface)
    ])
    unrecorded = capability_history.updated_history_entries(
        published,
        canonical,
        base_surface,
        canonical,
        refreshed_surface,
        initial_bootstrap=False,
        migrate_unpublished=False,
    )
    published_entries = capability_history.history_entries(published)
    assert unrecorded == published_entries + [base_entry], (
        "an unrecorded assigned base was not recorded before a pending change"
    )
    checks += 1

    # A counter move records the prior assigned state and the new one.
    bumped_surface = copy.deepcopy(refreshed_surface)
    bumped_surface["inventory_version"] += 1
    moved = capability_history.updated_history_entries(
        published,
        canonical,
        base_surface,
        canonical,
        bumped_surface,
        initial_bootstrap=False,
        migrate_unpublished=False,
    )
    assert moved == published_entries + [
        base_entry,
        capability_history.history_entry(canonical, bumped_surface),
    ], "a counter move did not record the prior and the assigned state"
    checks += 1

    bumped_manifest = copy.deepcopy(canonical)
    bumped_manifest["manifest_revision"] += 1
    revised = capability_history.updated_history_entries(
        published,
        canonical,
        base_surface,
        bumped_manifest,
        base_surface,
        initial_bootstrap=False,
        migrate_unpublished=False,
    )
    assert revised[-2] == base_entry
    assert revised[-1] == capability_history.history_entry(bumped_manifest, base_surface)
    assert len(revised) == len(published_entries) + 2
    checks += 1

    with tempfile.TemporaryDirectory(prefix="pulp-agent-transaction-") as temp:
        root = pathlib.Path(temp)
        journal = root / "transaction.json"
        staged = root / ".staged-output"
        synced_directories: list[pathlib.Path] = []
        original_fsync_directory = transaction._fsync_directory
        transaction._fsync_directory = synced_directories.append
        try:
            transaction._write_staged(staged, b"durable staged output\n")
        finally:
            transaction._fsync_directory = original_fsync_directory
        assert staged.read_bytes() == b"durable staged output\n"
        assert synced_directories == [root]

        outputs = {
            root / "manifest.json": "new manifest\n",
            root / "surface.json": "new surface\n",
            root / "history.json": "new history\n",
            root / "fixture.cpp": "new fixture\n",
        }
        for path in outputs:
            path.write_text("old\n")
        try:
            transaction.write_transaction(
                outputs, journal, root=root, interrupt_after=2
            )
        except transaction.SimulatedInterruption:
            pass
        else:
            raise AssertionError("transaction interruption control did not interrupt")
        assert journal.is_file()
        assert {path.read_text() for path in outputs} == {
            "old\n",
            "new manifest\n",
            "new surface\n",
        }
        assert transaction.recover_transaction(journal, outputs, root=root)
        assert not journal.exists()
        assert all(path.read_text() == expected for path, expected in outputs.items())

        outside = root / "outside-user-file"
        outside.write_text("preserve me\n")
        malicious_staged = root / f".{outside.name}.{'a' * 32}.staged"
        malicious_staged.write_text("overwrite\n")
        journal.write_text(
            json.dumps(
                {
                    "schema": transaction.TRANSACTION_SCHEMA,
                    "entries": [
                        {
                            "target": str(outside),
                            "staged": str(malicious_staged),
                            "sha256": transaction._digest(
                                malicious_staged.read_bytes()
                            ),
                        }
                    ],
                }
            )
        )
        try:
            transaction.recover_transaction(journal, outputs, root=root)
        except RuntimeError as error:
            assert "targets do not match generated outputs" in str(error)
        else:
            raise AssertionError("malicious transaction target unexpectedly accepted")
        assert outside.read_text() == "preserve me\n"

        transaction_id = "b" * 32
        entries = []
        for index, target in enumerate(outputs):
            target = target.resolve()
            staged_path = target.with_name(
                f".{target.name}.{transaction_id}.staged"
            )
            if index == 0:
                staged_path = root / f".wrong-name.{transaction_id}.staged"
            entries.append({
                "target": str(target),
                "staged": str(staged_path),
                "sha256": "0" * 64,
            })
        journal.write_text(
            json.dumps({"schema": transaction.TRANSACTION_SCHEMA, "entries": entries})
        )
        try:
            transaction.recover_transaction(journal, outputs, root=root)
        except RuntimeError as error:
            assert "invalid staged capability output path" in str(error)
        else:
            raise AssertionError("malicious staged path unexpectedly accepted")

        if os.name != "nt":
            journal.unlink()
            repository = root / "repository"
            repository.mkdir()
            outside_output = root / "outside-generated-output"
            outside_output.write_text("preserve me\n")
            linked_output = repository / "manifest.json"
            linked_output.symlink_to(outside_output)
            try:
                transaction.write_transaction(
                    {linked_output: "overwrite\n"},
                    repository / "transaction.json",
                    root=repository,
                )
            except RuntimeError as error:
                assert "may not be a symlink" in str(error)
            else:
                raise AssertionError("symlinked transaction target unexpectedly accepted")
            assert outside_output.read_text() == "preserve me\n"
    checks += 1

    for field, weakened in (
        ("repeatability", "not_promised"),
        ("platform_scope", "same_build"),
        ("transport_history", "input"),
    ):
        weakening = copy.deepcopy(canonical)
        weakening["manifest_revision"] += 1
        row = next(
            item for item in weakening["capabilities"] if item["key"] == "timebase.tick"
        )
        row["determinism"][field] = weakened
        row["contract_version"]["minor"] += 1
        refresh_digest(row)
        expect_problem(
            manifest.evolution_problems(
                canonical, weakening, allow_unpublished_migration=False
            ),
            "breaking change without a major increase",
        )
        checks += 1

    partition_weakening = copy.deepcopy(canonical)
    partition_weakening["manifest_revision"] += 1
    row = next(
        item
        for item in partition_weakening["capabilities"]
        if item["key"] == "sequence.host-transport-projector"
    )
    row["determinism"]["block_partition"] = "not_applicable"
    row["contract_version"]["minor"] += 1
    refresh_digest(row)
    expect_problem(
        manifest.evolution_problems(
            canonical, partition_weakening, allow_unpublished_migration=False
        ),
        "breaking change without a major increase",
    )
    checks += 1

    invariant_previous = copy.deepcopy(canonical)
    row = next(
        item
        for item in invariant_previous["capabilities"]
        if item["key"] == "sequence.host-transport-projector"
    )
    row["determinism"]["block_partition"] = "invariant"
    refresh_digest(row)
    fixed_partition = copy.deepcopy(invariant_previous)
    fixed_partition["manifest_revision"] += 1
    row = next(
        item
        for item in fixed_partition["capabilities"]
        if item["key"] == "sequence.host-transport-projector"
    )
    row["determinism"]["block_partition"] = "fixed_partition_only"
    row["contract_version"]["minor"] += 1
    refresh_digest(row)
    expect_problem(
        manifest.evolution_problems(
            invariant_previous, fixed_partition, allow_unpublished_migration=False
        ),
        "breaking change without a major increase",
    )
    checks += 1

    removed_determinism = copy.deepcopy(canonical)
    removed_determinism["manifest_revision"] += 1
    row = removed_determinism["capabilities"][0]
    row.pop("determinism")
    row["contract_version"]["minor"] += 1
    refresh_digest(row)
    expect_problem(
        manifest.evolution_problems(
            canonical, removed_determinism, allow_unpublished_migration=False
        ),
        "breaking change without a major increase",
    )
    checks += 1

    stronger_previous = copy.deepcopy(canonical)
    stronger_previous["manifest_revision"] -= 1
    row = next(
        item
        for item in stronger_previous["capabilities"]
        if item["key"] == "audio.instrument-voice-allocator"
    )
    row["contract_version"] = {"major": 1, "minor": 0}
    row["determinism"]["repeatability"] = "not_promised"
    refresh_digest(row)
    assert not manifest.evolution_problems(
        stronger_previous, canonical, allow_unpublished_migration=False
    )
    checks += 1

    major_weakening = copy.deepcopy(canonical)
    major_weakening["manifest_revision"] += 1
    row = next(
        item for item in major_weakening["capabilities"] if item["key"] == "timebase.tick"
    )
    row["determinism"]["repeatability"] = "not_promised"
    row["contract_version"] = {"major": 2, "minor": 0}
    refresh_digest(row)
    assert not manifest.evolution_problems(
        canonical, major_weakening, allow_unpublished_migration=False
    )
    checks += 1

    successor = copy.deepcopy(canonical)
    successor["manifest_revision"] += 1
    successor_row = copy.deepcopy(successor["capabilities"][0])
    successor_row["key"] += "-relaxed"
    successor_row["contract_version"] = {"major": 1, "minor": 0}
    successor_row["determinism"]["repeatability"] = "not_promised"
    refresh_digest(successor_row)
    old_row = successor["capabilities"][0]
    old_row["status"] = "deprecated"
    old_row["contract_version"] = {"major": 2, "minor": 0}
    old_row["evolution"] = {
        "state": "deprecated",
        "introduced_in": {"major": 1, "minor": 0},
        "deprecated_in": {"major": 2, "minor": 0},
        "replacement_key": successor_row["key"],
    }
    refresh_digest(old_row)
    successor["capabilities"].append(successor_row)
    assert not manifest.evolution_problems(
        canonical, successor, allow_unpublished_migration=False
    )
    checks += 1

    breaking = copy.deepcopy(canonical)
    breaking["manifest_revision"] += 1
    row = breaking["capabilities"][0]
    row["bindings"][0]["qualified_name"] += "Replacement"
    row["contract_version"]["minor"] += 1
    refresh_digest(row)
    expect_problem(
        manifest.evolution_problems(
            canonical, breaking, allow_unpublished_migration=False
        ),
        "breaking change without a major increase",
    )
    checks += 1

    removed = copy.deepcopy(canonical)
    removed["manifest_revision"] += 1
    removed["capabilities"] = removed["capabilities"][1:]
    expect_problem(
        manifest.evolution_problems(
            canonical, removed, allow_unpublished_migration=False
        ),
        "removed capability lacks a tombstone",
    )
    checks += 1

    active_removed = copy.deepcopy(canonical)
    active_removed["manifest_revision"] += 1
    old = active_removed["capabilities"].pop(0)
    active_removed["tombstones"] = [{
        "key": old["key"],
        "last_contract_version": old["contract_version"],
        "last_contract_digest": old["contract_digest"],
        "status": "removed",
        "introduced_in": old["evolution"]["introduced_in"],
        "deprecated_in": old["contract_version"],
        "removed_in_manifest_revision": active_removed["manifest_revision"],
        "reason": "Synthetic direct removal must fail without a published window.",
        "replacement_key": None,
    }]
    expect_problem(
        manifest.evolution_problems(
            canonical, active_removed, allow_unpublished_migration=False
        ),
        "only after a published deprecated revision",
    )
    checks += 1

    deprecated = copy.deepcopy(canonical)
    deprecated["manifest_revision"] += 1
    old = deprecated["capabilities"][0]
    old["contract_version"] = {"major": 2, "minor": 0}
    old["status"] = "deprecated"
    old["evolution"] = {
        "state": "deprecated",
        "introduced_in": {"major": 1, "minor": 0},
        "deprecated_in": {"major": 2, "minor": 0},
        "replacement_key": deprecated["capabilities"][1]["key"],
    }
    refresh_digest(old)
    assert not manifest.evolution_problems(
        canonical, deprecated, allow_unpublished_migration=False
    )
    removed_after_window = copy.deepcopy(deprecated)
    removed_after_window["manifest_revision"] += 1
    old = removed_after_window["capabilities"].pop(0)
    removed_after_window["tombstones"] = [{
        "key": old["key"],
        "last_contract_version": old["contract_version"],
        "last_contract_digest": old["contract_digest"],
        "status": "removed",
        "introduced_in": old["evolution"]["introduced_in"],
        "deprecated_in": old["evolution"]["deprecated_in"],
        "removed_in_manifest_revision": removed_after_window["manifest_revision"],
        "reason": "Synthetic removal follows a separately published deprecated revision.",
        "replacement_key": old["evolution"]["replacement_key"],
    }]
    assert not manifest.evolution_problems(
        deprecated, removed_after_window, allow_unpublished_migration=False
    )
    checks += 2

    added = copy.deepcopy(canonical)
    added["manifest_revision"] += 1
    new_row = copy.deepcopy(added["capabilities"][0])
    new_row["key"] = "audio.new-capability"
    new_row["contract_version"] = {"major": 2, "minor": 0}
    refresh_digest(new_row)
    added["capabilities"].append(new_row)
    expect_problem(
        manifest.evolution_problems(
            canonical, added, allow_unpublished_migration=False
        ),
        "new capability must start at contract version 1.0",
    )
    checks += 1

    orphan = copy.deepcopy(canonical)
    orphan["manifest_revision"] += 1
    orphan["tombstones"].append(
        {
            "key": "audio.never-existed",
            "last_contract_version": {"major": 1, "minor": 0},
            "last_contract_digest": "sha256:" + "0" * 64,
            "status": "removed",
            "introduced_in": {"major": 1, "minor": 0},
            "deprecated_in": {"major": 1, "minor": 0},
            "removed_in_manifest_revision": orphan["manifest_revision"],
            "reason": "This synthetic key never existed in the prior manifest.",
            "replacement_key": None,
        }
    )
    expect_problem(
        manifest.evolution_problems(
            canonical, orphan, allow_unpublished_migration=False
        ),
        "capability tombstone has no removed prior key",
    )
    checks += 1

    history = capability_history.history_document([
        capability_history.history_entry(
            canonical,
            capability_store.load_surface(ROOT),
        )
    ])
    bypass = copy.deepcopy(canonical)
    bypass["capabilities"][0]["scheduling"] = "edited-source-and-snapshot"
    refresh_digest(bypass["capabilities"][0])
    expect_problem(
        manifest.history_problems(
            history,
            bypass,
            capability_store.load_surface(ROOT),
        ),
        "changed without a contract_version increase",
    )
    checks += 1

    # A rewritten earlier entry is refused even when the rewrite is itself a
    # well-formed history: append-only compares the expanded material.
    rewritten_entry = copy.deepcopy(capability_history.history_entries(history)[0])
    rewritten_entry["manifest"]["capabilities"][0]["summary"] += " (rewritten)"
    rewritten_entry["entry_digest"] = surface.canonical_digest(
        {"manifest": rewritten_entry["manifest"], "surface": rewritten_entry["surface"]})
    rewritten = capability_history.history_document([rewritten_entry])
    expect_problem(
        manifest.append_only_history_problems(history, rewritten),
        "not append-only",
    )
    checks += 1

    # GitHub's checkout is intentionally shallow and need not create an
    # origin/main remote-tracking ref. The event-resolution contract only needs
    # a known local commit for its positive control, so use HEAD directly.
    protected_sha = subprocess.run(
        ["git", "rev-parse", "HEAD^{commit}"],
        cwd=ROOT,
        text=True,
        capture_output=True,
        check=True,
    ).stdout.strip()
    with tempfile.TemporaryDirectory(prefix="pulp-agent-shallow-base-") as temp:
        event_path = pathlib.Path(temp) / "event.json"
        event_path.write_text(
            json.dumps({"pull_request": {"base": {"sha": protected_sha}}})
        )
        held = {
            name: os.environ.get(name)
            for name in (
                "GITHUB_ACTIONS",
                "GITHUB_EVENT_PATH",
                "GITHUB_SHA",
                "PULP_AGENT_CAPABILITY_BASE_REF",
            )
        }
        os.environ.pop("PULP_AGENT_CAPABILITY_BASE_REF", None)
        os.environ["GITHUB_ACTIONS"] = "true"
        os.environ["GITHUB_EVENT_PATH"] = str(event_path)
        os.environ["GITHUB_SHA"] = "f" * 40
        try:
            assert manifest._resolve_protected_tip(
                ROOT, "refs/remotes/origin/definitely-missing"
            ) == protected_sha
            event_base = subprocess.run(
                ["git", "rev-parse", "HEAD^{commit}"],
                cwd=ROOT,
                text=True,
                capture_output=True,
                check=True,
            ).stdout.strip()
            event_path.write_text(
                json.dumps({"pull_request": {"base": {"sha": event_base}}})
            )
            assert manifest._resolve_protected_tip(ROOT, "origin/main") == event_base
            event_path.write_text(
                json.dumps({"merge_group": {"base_sha": protected_sha}})
            )
            assert manifest._resolve_protected_tip(
                ROOT, "refs/remotes/origin/definitely-missing"
            ) == protected_sha
            event_path.write_text("{}")
            assert manifest._resolve_protected_tip(
                ROOT, "refs/remotes/origin/definitely-missing"
            ) is None
            # 13441-r7-f5: a push that creates a ref sends the all-zero
            # "before" sentinel at the repository's native width (64 zeros for
            # SHA-256). It names no commit, so the gate takes the local-ref
            # fallback instead of trying to resolve or fetch it.
            for width in (40, 64):
                event_path.write_text(json.dumps({"before": "0" * width}), encoding="utf-8")
                comparison = capability_history._resolve_protected_comparison(
                    ROOT, "refs/remotes/origin/definitely-missing"
                )
                assert comparison.source == "local_ref", (width, comparison)
        finally:
            for name, value in held.items():
                if value is None:
                    os.environ.pop(name, None)
                else:
                    os.environ[name] = value
    checks += 4

    held_path = os.environ.get("PATH")
    os.environ["PATH"] = ""
    try:
        assert manifest._git_output(ROOT, ["rev-parse", "HEAD"]) is None
    finally:
        if held_path is None:
            os.environ.pop("PATH", None)
        else:
            os.environ["PATH"] = held_path
    checks += 1

    return checks


def exercise_surface_mutations() -> int:
    checks = 0
    with tempfile.TemporaryDirectory(prefix="pulp-agent-surface-") as temp:
        root = pathlib.Path(temp)
        for public_root in surface.PUBLIC_ROOTS:
            (root / public_root["source"]).mkdir(parents=True)
        for include in surface.REVIEWED_HOST_HEADERS:
            header = root / "core/host/include" / include
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text("#pragma once\n")
        directory = root / "core/signal/include/pulp/signal"
        legacy = directory / "legacy.hpp"
        legacy.write_text("#pragma once\nstruct Existing {};\n")
        baseline = surface.baseline_document(root, [])
        baseline_digest = baseline["entries_digest"]

        added = directory / "new_algorithm.hpp"
        added.write_text("#pragma once\nstruct NewAlgorithm {};\n")
        _, problems = surface.build_surface_document(
            root,
            binding_claims=[],
            reviewed_headers=[],
            tombstones=[],
            baseline=baseline,
            expected_baseline_digest=baseline_digest,
        )
        expect_problem(problems, "unclassified public header: pulp/signal/new_algorithm.hpp")
        checks += 1
        added.unlink()

        legacy.write_text("#pragma once\nstruct Existing {};\nstruct AddedSymbol {};\n")
        _, problems = surface.build_surface_document(
            root,
            binding_claims=[],
            reviewed_headers=[],
            tombstones=[],
            baseline=baseline,
            expected_baseline_digest=baseline_digest,
        )
        expect_problem(problems, "public header fingerprint changed")
        checks += 1

        legacy.unlink()
        _, problems = surface.build_surface_document(
            root,
            binding_claims=[],
            reviewed_headers=[],
            tombstones=[],
            baseline=baseline,
            expected_baseline_digest=baseline_digest,
        )
        expect_problem(problems, "removed without a surface tombstone")
        checks += 1

        grown = copy.deepcopy(baseline)
        grown["entries"].append(
            {"include": "pulp/signal/added.hpp", "fingerprint": "sha256:" + "0" * 64}
        )
        grown["frozen_count"] = len(grown["entries"])
        grown["entries_digest"] = surface.canonical_digest(grown["entries"])
        expect_problem(
            surface.validate_baseline(grown, baseline_digest),
            "legacy baseline digest changed",
        )
        checks += 1

        missing_root = root / surface.PUBLIC_ROOTS[0]["source"]
        missing_root.rmdir()
        try:
            surface.discover_headers(root)
        except RuntimeError as error:
            assert "declared public capability root is missing" in str(error)
        else:
            raise AssertionError("missing declared public root was silently ignored")
        checks += 1

    canonical_surface, surface_problems = manifest.build_surface(ROOT)
    assert not surface_problems, surface_problems
    surface_schema = json.loads((ROOT / surface.SURFACE_SCHEMA_FILE).read_text())
    duplicate_root = copy.deepcopy(canonical_surface)
    duplicate_root["roots"].append(copy.deepcopy(duplicate_root["roots"][0]))
    expect_problem(
        json_schema_lite.validate(duplicate_root, surface_schema),
        "array items are not unique",
    )
    checks += 1

    reordered_duplicate_root = copy.deepcopy(canonical_surface)
    first_root = reordered_duplicate_root["roots"][0]
    reordered_duplicate_root["roots"].append(
        {
            "source": first_root["source"],
            "install_prefix": first_root["install_prefix"],
            "domain": first_root["domain"],
        }
    )
    expect_problem(
        json_schema_lite.validate(reordered_duplicate_root, surface_schema),
        "array items are not unique",
    )
    checks += 1

    invalid_domain = copy.deepcopy(canonical_surface)
    invalid_domain["roots"][0]["domain"] = "invented"
    expect_problem(
        json_schema_lite.validate(invalid_domain, surface_schema),
        "is not one of",
    )
    checks += 1

    previous_surface = {
        "schema": surface.SURFACE_SCHEMA,
        "inventory_version": 1,
        "headers": [
            {
                "include": "pulp/signal/reviewed.hpp",
                "fingerprint": "sha256:" + "1" * 64,
                "disposition": "capability_support",
            }
        ],
        "tombstones": [],
    }
    removed_without_tombstone = {
        "schema": surface.SURFACE_SCHEMA,
        "inventory_version": 2,
        "headers": [],
        "tombstones": [],
    }
    expect_problem(
        manifest.surface_evolution_problems(
            previous_surface,
            removed_without_tombstone,
            surface.SURFACE_SCHEMA,
        ),
        "removed reviewed header lacks a tombstone",
    )
    checks += 1

    changed_reviewed = copy.deepcopy(previous_surface)
    changed_reviewed["inventory_version"] = 2
    changed_reviewed["headers"][0]["fingerprint"] = "sha256:" + "3" * 64
    assert not manifest.surface_evolution_problems(
        previous_surface, changed_reviewed, surface.SURFACE_SCHEMA
    )
    removed_reviewed = copy.deepcopy(changed_reviewed)
    removed_reviewed["inventory_version"] = 3
    removed_reviewed["headers"] = []
    removed_reviewed["tombstones"] = [{
        "include": "pulp/signal/reviewed.hpp",
        "last_fingerprint": "sha256:" + "3" * 64,
        "removed_in_inventory_version": 3,
        "reason": "Synthetic reviewed header removal uses its immediately prior fingerprint.",
    }]
    assert not manifest.surface_evolution_problems(
        changed_reviewed, removed_reviewed, surface.SURFACE_SCHEMA
    )
    retained_tombstone = copy.deepcopy(removed_reviewed)
    retained_tombstone["inventory_version"] = 4
    retained_tombstone["headers"] = [{
        "include": "pulp/signal/other.hpp",
        "fingerprint": "sha256:" + "4" * 64,
        "disposition": "infrastructure",
    }]
    assert not manifest.surface_evolution_problems(
        removed_reviewed, retained_tombstone, surface.SURFACE_SCHEMA
    )
    checks += 3

    orphan_surface_tombstone = copy.deepcopy(previous_surface)
    orphan_surface_tombstone["inventory_version"] = 2
    orphan_surface_tombstone["tombstones"] = [
        {
            "include": "pulp/signal/never-existed.hpp",
            "last_fingerprint": "sha256:" + "2" * 64,
            "removed_in_inventory_version": 2,
            "reason": "This synthetic header never existed in the prior ledger.",
        }
    ]
    expect_problem(
        manifest.surface_evolution_problems(
            previous_surface,
            orphan_surface_tombstone,
            surface.SURFACE_SCHEMA,
        ),
        "surface tombstone has no removed prior header",
    )
    checks += 1

    return checks


def exercise_compatibility(canonical: dict) -> int:
    vocabulary_tool = ROOT / "tools/dsp_vocabulary.py"
    spec = importlib.util.spec_from_file_location(
        "pulp_dsp_vocabulary_test", vocabulary_tool
    )
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    header_projection = module.scan_headers()
    assert list(header_projection) == sorted(header_projection), (
        "legacy signal projection must be filesystem-order independent"
    )
    expected_json = json.dumps(header_projection, indent=2) + "\n"
    legacy = subprocess.run(
        [sys.executable, str(vocabulary_tool), "--json"],
        cwd=ROOT,
        text=True,
        capture_output=True,
        check=True,
    )
    assert legacy.stdout == expected_json, "legacy JSON output bypassed the manifest"
    legacy_markdown = subprocess.run(
        [sys.executable, str(vocabulary_tool)],
        cwd=ROOT,
        text=True,
        capture_output=True,
        check=True,
    )
    assert legacy_markdown.stdout == module.markdown(header_projection) + "\n"
    with tempfile.TemporaryDirectory(prefix="pulp-installed-vocabulary-") as temp:
        installed = pathlib.Path(temp)
        manifest_file = pathlib.Path("docs/status/agent-capabilities.json")
        installed_tool = installed / "tools/dsp_vocabulary.py"
        installed_manifest = installed / manifest_file
        installed_tool.parent.mkdir(parents=True)
        installed_manifest.parent.mkdir(parents=True)
        shutil.copy2(vocabulary_tool, installed_tool)
        shutil.copy2(ROOT / manifest_file, installed_manifest)
        installed_result = subprocess.run(
            [sys.executable, str(installed_tool), "--json"],
            cwd=installed,
            text=True,
            capture_output=True,
            check=True,
        )
        assert installed_result.stdout == expected_json, (
            "installed vocabulary unexpectedly depends on repo-only modules"
        )
    vocabulary = json.loads(legacy.stdout)
    manifest_projection = canonical["compatibility"]["signal_vocabulary"]["entries"]
    assert vocabulary == manifest_projection == header_projection
    fast_math = next(
        row
        for row in vocabulary["fast_math.hpp"]
        if row["class"] == "FastMath"
    )
    assert "soft_clip(float x)" in fast_math["methods"]
    assert not any("simd_float4" in method for method in fast_math["methods"])
    advertised_signal = [
        row for row in canonical["capabilities"] if row["domain"] == "signal"
    ]
    projected_type_bindings = 0
    for row in advertised_signal:
        for item in row["bindings"]:
            if not item["include"].startswith("pulp/signal/"):
                continue
            if item["kind"] != "cpp_type":
                continue
            relative = item["include"].removeprefix("pulp/signal/")
            if relative not in vocabulary:
                continue
            class_name = item["qualified_name"].split("::")[-1].split("<", 1)[0]
            if any(entry["class"] == class_name for entry in vocabulary[relative]):
                projected_type_bindings += 1
    # The frozen compatibility scanner intentionally misses structs and some
    # one-line template declarations. The typed manifest is authoritative for
    # those bindings, while this assertion proves that its legacy-compatible
    # subset still flows through the generated projection.
    assert projected_type_bindings > 0
    return 4


def _git(repo: pathlib.Path, *arguments: str) -> str:
    return subprocess.run(
        ["git", *arguments],
        cwd=repo,
        text=True,
        capture_output=True,
        check=True,
    ).stdout.strip()


def exercise_base_drift() -> int:
    """The protected base must not move when a shared `origin/main` advances.

    ~134 worktrees share one `.git` on the build hosts, so a fetch in any
    sibling advances `origin/main` for every one of them, mid-validation
    included. Resolving the base from that moving tip made a clean pinned tree
    report three STALE lines it had no way to cause, and re-running never
    helped because the tip kept moving — reproducible, but misattributed.

    Both directions are asserted here. A check that stopped failing would
    "pass" this fix while silently losing its teeth, so the tampered-base case
    matters as much as the drift case.
    """
    checks = 0
    with tempfile.TemporaryDirectory(prefix="pulp-agent-base-drift-") as temp:
        repo = pathlib.Path(temp)
        _git(repo, "init", "--quiet", "--initial-branch=main", ".")
        _git(repo, "config", "user.email", "test@pulp.invalid")
        _git(repo, "config", "user.name", "pulp test")
        (repo / "seed.txt").write_text("seed\n")
        _git(repo, "add", "seed.txt")
        _git(repo, "commit", "--quiet", "-m", "seed")
        fork_point = _git(repo, "rev-parse", "HEAD")

        # A feature branch forks here and stops. Nothing it does afterwards can
        # depend on commits that land on main later.
        _git(repo, "checkout", "--quiet", "-b", "feature")
        (repo / "feature.txt").write_text("feature\n")
        _git(repo, "add", "feature.txt")
        _git(repo, "commit", "--quiet", "-m", "feature work")
        feature_head = _git(repo, "rev-parse", "HEAD")

        # Meanwhile main advances, exactly as a sibling worktree's fetch does.
        _git(repo, "checkout", "--quiet", "main")
        (repo / "later.txt").write_text("later\n")
        _git(repo, "add", "later.txt")
        _git(repo, "commit", "--quiet", "-m", "main moves on")
        advanced_tip = _git(repo, "rev-parse", "HEAD")
        _git(repo, "update-ref", "refs/remotes/origin/main", advanced_tip)
        _git(repo, "checkout", "--quiet", "feature")

        assert advanced_tip != fork_point
        resolved = capability_history._resolve_local_base(repo, "origin/main")
        assert resolved == fork_point, (
            "protected base must fall back to the merge-base when the shared "
            f"origin/main advances; got {resolved!r}, wanted {fork_point!r}"
        )
        assert resolved != advanced_tip
        checks += 1

        # Advancing the tip again must not move the answer. This is the
        # property the whole fix exists for: a validation pinned to one commit
        # gets one base, no matter what the fleet does to the ref meanwhile.
        (repo / "later2.txt").write_text("later again\n")
        _git(repo, "add", "later2.txt")
        _git(repo, "checkout", "--quiet", "main")
        _git(repo, "commit", "--quiet", "-m", "main moves again")
        _git(repo, "update-ref", "refs/remotes/origin/main", _git(repo, "rev-parse", "HEAD"))
        _git(repo, "checkout", "--quiet", "feature")
        assert capability_history._resolve_local_base(repo, "origin/main") == fork_point
        checks += 1

        # A base that IS an ancestor is already well-posed and must be used
        # verbatim — the merge-base fallback is for drift, not a blanket rewrite.
        _git(repo, "update-ref", "refs/remotes/origin/main", fork_point)
        assert capability_history._resolve_local_base(repo, "origin/main") == fork_point
        checks += 1

        # HEAD itself resolves to HEAD, so a checkout sitting on the base still
        # gets a real comparison rather than a skipped one.
        assert capability_history._resolve_local_base(repo, "HEAD") == feature_head
        checks += 1

        # An unresolvable ref stays unresolvable: the fallback must not
        # manufacture a base out of an operator's typo.
        assert capability_history._resolve_local_base(repo, "origin/nonexistent") is None
        checks += 1
    return checks


def exercise_counters_assigned_at_land(canonical: dict) -> int:
    """Branches leave the counters at the base; the version-at-land bump assigns.

    Each rule is paired with the strict behaviour it relaxes, so a check that
    stopped discriminating fails here."""
    import argparse

    checks = 0
    surface_doc = manifest.build_surface(ROOT)[0]
    published = copy.deepcopy(canonical)
    history = capability_history.history_document(
        [capability_history.history_entry(published, surface_doc)])

    changed = copy.deepcopy(published)
    changed["capabilities"][0]["summary"] += " (edited)"
    assigned = copy.deepcopy(changed)
    assigned["manifest_revision"] += 1

    # Pending: changed material under the counter the history last recorded.
    assert capability_history.pending_counters(history, changed, surface_doc) == (True, False)
    assert capability_history.pending_counters(history, published, surface_doc) == (False, False)
    assert capability_history.pending_counters(history, assigned, surface_doc) == (False, False)
    checks += 1

    strict = manifest.evolution_problems(published, changed, allow_unpublished_migration=False)
    expect_problem(strict, "manifest changed without a manifest_revision increase")
    assert "manifest changed without a manifest_revision increase" not in "\n".join(
        manifest.evolution_problems(published, changed, allow_unpublished_migration=False,
                                    unassigned=True))
    checks += 1

    # Assigning: the counter advances by exactly one over unchanged material.
    expect_problem(manifest.evolution_problems(changed, assigned, allow_unpublished_migration=False),
                   "manifest_revision changed without a manifest change")
    assert not manifest.evolution_problems(changed, assigned, allow_unpublished_migration=False,
                                           assigning=True)
    skipped = copy.deepcopy(assigned)
    skipped["manifest_revision"] += 1
    expect_problem(manifest.evolution_problems(changed, skipped, allow_unpublished_migration=False,
                                               assigning=True),
                   "manifest_revision changed without a manifest change")
    checks += 1

    surface_changed = copy.deepcopy(surface_doc)
    surface_changed["headers"][0]["fingerprint"] = "sha256:" + "b" * 64
    expect_problem(manifest.surface_evolution_problems(surface_doc, surface_changed,
                                                       surface.SURFACE_SCHEMA),
                   "public surface changed without an inventory_version increase")
    assert not manifest.surface_evolution_problems(surface_doc, surface_changed,
                                                   surface.SURFACE_SCHEMA, unassigned=True)
    assert capability_history.pending_counters(history, published, surface_changed) == (False, True)
    checks += 1

    # A pending state is never recorded: it names no contract identity. The
    # state that assigns it is recorded in the same write, so the next branch
    # starts from a recorded state.
    entries = capability_history.updated_history_entries(
        history, changed, surface_doc, assigned, surface_doc,
        initial_bootstrap=False, migrate_unpublished=False)
    assert entries == capability_history.history_entries(history) + [
        capability_history.history_entry(assigned, surface_doc)
    ], "a pending previous state was appended, or the assigned state was not"
    entries = capability_history.updated_history_entries(
        history, published, surface_doc, changed, surface_doc,
        initial_bootstrap=False, migrate_unpublished=False)
    assert entries == capability_history.history_entries(history), "a pending current state was appended"
    entries = capability_history.updated_history_entries(
        capability_history.history_document([]), published, surface_doc, changed, surface_doc,
        initial_bootstrap=False, migrate_unpublished=False)
    assert entries == [capability_history.history_entry(published, surface_doc)]
    checks += 1

    # The history check accepts a pending current snapshot, and still refuses a
    # changed snapshot whose counter went backwards.
    assert not [problem for problem in capability_history.history_problems(
        history, changed, surface_doc) if "without a manifest_revision increase" in problem]
    regressed = copy.deepcopy(changed)
    regressed["manifest_revision"] -= 1
    expect_problem(capability_history.history_problems(history, regressed, surface_doc),
                   "manifest changed without a manifest_revision increase")
    checks += 1

    # The release guard and the status report read the same rule.
    flags = argparse.Namespace(status=False, require_assigned=True, assign_pending=False)
    assert manifest.counter_status(ROOT, changed, surface_doc, history, flags) == 1
    assert manifest.counter_status(ROOT, assigned, surface_doc, history, flags) == 0
    assert manifest.counter_status(ROOT, published, surface_doc, history, flags) == 0
    result = run("--status")
    assert result.returncode == 0, result.stderr
    status = json.loads(result.stdout)
    assert set(status) == {"manifest_revision", "inventory_version"}
    assert all(item["state"] in {"assigned", "pending"} for item in status.values())
    checks += 1
    return checks


def _merge_texts(base: str, ours: str, theirs: str, name: str) -> tuple[bool, str]:
    """Run a real three-way git merge of one file; (clean, merged text)."""
    with tempfile.TemporaryDirectory(prefix="pulp-agent-merge-") as temp:
        repo = pathlib.Path(temp)
        _git(repo, "init", "--quiet", "--initial-branch=main", ".")
        _git(repo, "config", "user.email", "test@pulp.invalid")
        _git(repo, "config", "user.name", "pulp test")
        path = repo / name

        def commit(text: str, message: str) -> None:
            path.write_text(text, encoding="utf-8")
            _git(repo, "add", name)
            _git(repo, "commit", "--quiet", "--allow-empty", "-m", message)

        commit(base, "base")
        _git(repo, "checkout", "--quiet", "-b", "theirs")
        commit(theirs, "theirs")
        _git(repo, "checkout", "--quiet", "main")
        commit(ours, "ours")
        merged = subprocess.run(
            ["git", "merge", "--quiet", "--no-edit", "theirs"],
            cwd=repo, text=True, encoding="utf-8", capture_output=True,
        )
        return merged.returncode == 0, path.read_text(encoding="utf-8")


def _added_header(base: dict, include: str, domain: str) -> dict:
    """The surface ledger with one more reviewed header, counter unchanged."""
    record = {
        "domain": domain,
        "source": f"core/{domain}/include/{include}",
        "fingerprint": "sha256:" + "c" * 64,
        "include": include,
        "disposition": "infrastructure",
        "capability_keys": [],
        "rationale": "Synthetic header for the independent-branch merge test.",
    }
    return surface.assemble_surface_document(
        base["headers"] + [record], base["tombstones"], base["inventory_version"])


def exercise_independent_branches_merge_cleanly(canonical: dict) -> int:
    """Two branches that each add public surface merge without a conflict.

    Every open PR used to rewrite the same lines: a hand-bumped
    SURFACE_INVENTORY_VERSION / inventory_version, and the ledger's aggregate
    `counts`. The second PR to land conflicted, or merged cleanly to a wrong
    total that only --check on main noticed. Now a branch leaves both counters
    at the base (the change is pending), the ledger commits no totals, and the
    version-at-land bump assigns the counter and records the state in one
    serialized commit. Each step below runs the production function, and each
    relaxed rule is paired with the strict rule it must still enforce."""
    import agent_capability_rederive as rederive

    checks = 0
    base_surface = manifest.build_surface(ROOT)[0]
    base_text = surface.rendered(base_surface)
    history = capability_history.history_document(
        [capability_history.history_entry(canonical, base_surface)])

    # Same domain on purpose: the shared per-domain totals were the worst
    # case. Two headers at the SAME sorted position still conflict, as any
    # two insertions at one place in any file do; that is a real collision.
    branch_a = _added_header(base_surface, "pulp/audio/aa_branch_a.hpp", "audio")
    branch_b = _added_header(base_surface, "pulp/audio/zz_branch_b.hpp", "audio")
    both = surface.assemble_surface_document(
        base_surface["headers"] + [
            next(row for row in branch["headers"] if row["include"] == include)
            for branch, include in ((branch_a, "pulp/audio/aa_branch_a.hpp"),
                                    (branch_b, "pulp/audio/zz_branch_b.hpp"))
        ],
        base_surface["tombstones"], base_surface["inventory_version"])

    # 1. Each branch derives the base counters: the change can stay pending.
    for branch in (branch_a, branch_b):
        assert rederive.derive(canonical, branch, canonical, base_surface, history) == (
            canonical["manifest_revision"], base_surface["inventory_version"]
        ), "a branch on a recorded base was told to bump a counter"
    # Without the base history (or for a mixed base) it still advances.
    assert rederive.derive(canonical, branch_a, canonical, base_surface) == (
        canonical["manifest_revision"], base_surface["inventory_version"] + 1)
    checks += 1

    # 2. Each branch's --write: history untouched, the counter rules accept it.
    for branch in (branch_a, branch_b):
        entries = capability_history.updated_history_entries(
            history, canonical, base_surface, canonical, branch,
            initial_bootstrap=False, migrate_unpublished=False)
        assert entries == capability_history.history_entries(history), "a pending branch rewrote the history"
        assert not manifest._counter_problems(
            history, entries, canonical, base_surface, canonical, branch)
    checks += 1

    # 3. The two ledgers merge textually, with no conflict, to exactly what
    #    regeneration produces for the merged tree.
    clean, merged = _merge_texts(
        base_text, surface.rendered(branch_a), surface.rendered(branch_b),
        "agent-capability-surface.json")
    assert clean, "two independent surface additions conflicted:\n" + merged
    assert merged == surface.rendered(both), (
        "the merged ledger differs from the regenerated one (a committed "
        "aggregate merged to a wrong value)")
    assert capability_history.pending_counters(history, canonical, both) == (False, True)
    assert not capability_history.history_problems(history, canonical, both)
    checks += 1

    # 4. The bump assigns once for both and records the assigned state, so a
    #    branch cut after it also leaves the counter alone.
    assigned = copy.deepcopy(both)
    assigned["inventory_version"] += 1
    after_bump = capability_history.updated_history_entries(
        history, canonical, both, canonical, assigned,
        initial_bootstrap=False, migrate_unpublished=False)
    assert after_bump == capability_history.history_entries(history) + [
        capability_history.history_entry(canonical, assigned)]
    assert not manifest._counter_problems(
        history, after_bump, canonical, both, canonical, assigned)
    bumped_history = capability_history.history_document(after_bump)
    branch_c = _added_header(assigned, "pulp/midi/zz_branch_c.hpp", "midi")
    assert rederive.derive(canonical, branch_c, canonical, assigned, bumped_history) == (
        canonical["manifest_revision"], assigned["inventory_version"])
    entries_c = capability_history.updated_history_entries(
        bumped_history, canonical, assigned, canonical, branch_c,
        initial_bootstrap=False, migrate_unpublished=False)
    assert entries_c == after_bump
    assert not manifest._counter_problems(
        bumped_history, entries_c, canonical, assigned, canonical, branch_c), (
        "a branch cut after the bump could not leave its counter alone")
    checks += 1

    # 5. A base the history never recorded (a hand-bumped counter): every
    #    branch records the same prior state, byte-identical, so the
    #    append-only history still merges cleanly.
    old_base = copy.deepcopy(base_surface)
    old_base["inventory_version"] -= 1
    unrecorded = capability_history.history_document(
        [capability_history.history_entry(canonical, old_base)])
    appended = []
    for branch in (branch_a, branch_b):
        entries = capability_history.updated_history_entries(
            unrecorded, canonical, base_surface, canonical, branch,
            initial_bootstrap=False, migrate_unpublished=False)
        assert not manifest._counter_problems(
            unrecorded, entries, canonical, base_surface, canonical, branch)
        appended.append(capability_history.history_document(entries))
    assert appended[0] == appended[1]
    render = capability_history.rendered_history
    clean, merged = _merge_texts(
        render(unrecorded), render(appended[0]), render(appended[1]),
        "contract-history.json")
    assert clean and merged == render(appended[0])
    checks += 1

    # 6. The guards still hold under the relaxed counter rule.
    #    a) A mixed base (one side pending, the other an unrecorded hand bump)
    #       cannot stay pending on the unrecorded side.
    pending_manifest = copy.deepcopy(canonical)
    pending_manifest["capabilities"][0]["summary"] += " (edited)"
    mixed = capability_history.history_document([
        capability_history.history_entry(canonical, old_base)])
    assert capability_history.counters_that_can_stay(
        mixed, pending_manifest, base_surface) == (True, False)
    entries = capability_history.updated_history_entries(
        mixed, pending_manifest, base_surface, pending_manifest, branch_a,
        initial_bootstrap=False, migrate_unpublished=False)
    expect_problem(
        manifest._counter_problems(
            mixed, entries, pending_manifest, base_surface, pending_manifest, branch_a),
        "public surface changed without an inventory_version increase")
    #    b) Two materials never share a recorded counter.
    expect_problem(
        capability_history.history_problems(
            capability_history.history_document(
                capability_history.history_entries(history) + [capability_history.history_entry(canonical, both)]),
            canonical, both),
        "public surface changed without an inventory_version increase")
    #    c) A pending removal still needs its tombstone.
    removed = surface.assemble_surface_document(
        base_surface["headers"][1:], base_surface["tombstones"],
        base_surface["inventory_version"])
    if base_surface["headers"][0]["disposition"] != "legacy_unreviewed":
        expect_problem(
            manifest.surface_evolution_problems(
                base_surface, removed, surface.SURFACE_SCHEMA, unassigned=True),
            "removed reviewed header lacks a tombstone")
    else:
        expect_problem(
            manifest.surface_evolution_problems(
                base_surface, removed, surface.SURFACE_SCHEMA, unassigned=True),
            "lacks a tombstone")
    #    d) The committed ledger may not carry the derived totals again.
    with_counts = {**base_surface, "counts": surface.surface_counts(base_surface["headers"])}
    assert json_schema_lite.validate(
        with_counts, json.loads((ROOT / surface.SURFACE_SCHEMA_FILE).read_text(encoding="utf-8")))
    #    e) The derived totals still describe the ledger.
    totals = surface.surface_counts(both["headers"])
    assert totals["public_headers"] == len(base_surface["headers"]) + 2
    assert totals["by_disposition"]["infrastructure"] == surface.surface_counts(
        base_surface["headers"])["by_disposition"]["infrastructure"] + 2
    checks += 1
    return checks


def exercise_single_writer_recording(canonical: dict) -> int:
    """Only the base's own state or its assignment may be recorded past it.

    `--write` records an assigned state as soon as it produces one, so a
    branch that still hand-bumps a counter would record its own state too and
    recording would stop being single-writer. The protected-base comparison
    refuses that, through the real git read, while the paths that must keep
    working still pass: a pending branch, the version-at-land assignment, a
    branch recording an unrecorded base, and the mixed-base hand bump."""
    checks = 0
    needle = "neither the protected base's own state nor its version-at-land assignment"
    base_surface = manifest.build_surface(ROOT)[0]
    branch_a = _added_header(base_surface, "pulp/audio/aa_branch_a.hpp", "audio")
    entry = capability_history.history_entry
    document = capability_history.history_document

    def bumped(doc: dict, key: str) -> dict:
        result = copy.deepcopy(doc)
        result[key] += 1
        return result

    def problems(base_manifest: dict, base_surface_doc: dict, base_entries: list,
                 entries: list, current_manifest: dict, current_surface: dict) -> list[str]:
        with tempfile.TemporaryDirectory(prefix="pulp-agent-single-writer-") as temp:
            repo = pathlib.Path(temp)
            _git(repo, "init", "--quiet", "--initial-branch=main", ".")
            _git(repo, "config", "user.email", "test@pulp.invalid")
            _git(repo, "config", "user.name", "pulp test")
            files = {
                capability_history.SNAPSHOT:
                    json.dumps(base_manifest, indent=2, ensure_ascii=False) + "\n",
                surface.SURFACE_SNAPSHOT: surface.rendered(base_surface_doc),
                capability_history.HISTORY_FILE:
                    capability_history.rendered_history(document(base_entries)),
            }
            for relative, text in files.items():
                (repo / relative).parent.mkdir(parents=True, exist_ok=True)
                (repo / relative).write_text(text, encoding="utf-8")
                _git(repo, "add", str(relative))
            _git(repo, "commit", "--quiet", "-m", "protected base")
            saved = os.environ.get("PULP_AGENT_CAPABILITY_BASE_REF")
            os.environ["PULP_AGENT_CAPABILITY_BASE_REF"] = "main"
            try:
                return capability_history.protected_base_problems(
                    repo, document(entries), current_manifest, current_surface)
            finally:
                if saved is None:
                    os.environ.pop("PULP_AGENT_CAPABILITY_BASE_REF", None)
                else:
                    os.environ["PULP_AGENT_CAPABILITY_BASE_REF"] = saved

    # A recorded base: a branch that hand-bumps and records its state is refused,
    hand = bumped(branch_a, "inventory_version")
    recorded = [entry(canonical, base_surface)]
    expect_problem(
        problems(canonical, base_surface, recorded,
                 recorded + [entry(canonical, hand)], canonical, hand),
        needle)
    # ... while the same change left pending records nothing and passes.
    assert not problems(canonical, base_surface, recorded, recorded, canonical, branch_a)
    checks += 1

    # A pending base: the version-at-land assignment (base material, pending
    # counter + 1) passes; an "assignment" that also carries new material is
    # a second writer and is refused.
    assigned = bumped(branch_a, "inventory_version")
    assert not problems(canonical, branch_a, recorded,
                        recorded + [entry(canonical, assigned)], canonical, assigned)
    extra = _added_header(assigned, "pulp/audio/zz_branch_b.hpp", "audio")
    expect_problem(
        problems(canonical, branch_a, recorded,
                 recorded + [entry(canonical, extra)], canonical, extra),
        needle)
    checks += 1

    # An unrecorded base: the branch that records the base's own state passes.
    old_base = copy.deepcopy(base_surface)
    old_base["inventory_version"] -= 1
    unrecorded = [entry(canonical, old_base)]
    assert not [problem for problem in problems(
        canonical, base_surface, unrecorded,
        unrecorded + [entry(canonical, base_surface)], canonical, branch_a)
        if needle in problem]
    # A mixed base (manifest pending, surface an unrecorded hand bump): the
    # documented surface hand bump records nothing, so it is not refused.
    pending_manifest = copy.deepcopy(canonical)
    pending_manifest["capabilities"][0]["summary"] += " (edited)"
    mixed_bump = bumped(branch_a, "inventory_version")
    assert not [problem for problem in problems(
        pending_manifest, base_surface, unrecorded, unrecorded,
        pending_manifest, mixed_bump) if needle in problem]
    checks += 1
    return checks


def _workflow_steps(text: str) -> list[dict[str, str]]:
    """The steps of a single-job workflow as {"name", "id", "if", "run", <env>}.

    Read as text: the gate Python has no PyYAML. Only the shapes auto-release.yml
    uses are understood: `- name:` starts a step, `key: value` and folded
    `key: >-` / literal `key: |` blocks at step level, and one `env:` map."""
    steps: list[dict[str, str]] = []
    lines = text.splitlines()
    index = 0
    while index < len(lines):
        line = lines[index]
        if line.lstrip().startswith("- name:") and line.startswith("      - "):
            steps.append({"name": line.split(":", 1)[1].strip()})
            index += 1
            continue
        if steps and line.startswith("        ") and not line.startswith("         "):
            key, _, value = line.strip().partition(":")
            value = value.strip()
            if value in ("|", ">-", ">"):
                block = []
                index += 1
                while index < len(lines) and (lines[index].startswith("          ")
                                              or not lines[index].strip()):
                    block.append(lines[index][10:])
                    index += 1
                joiner = "\n" if value == "|" else " "
                steps[-1][key] = joiner.join(block).strip() + ("\n" if value == "|" else "")
                continue
            if key == "env":
                index += 1
                while index < len(lines) and lines[index].startswith("          "):
                    env_key, _, env_value = lines[index].strip().partition(":")
                    if not env_key.startswith("#"):
                        steps[-1][env_key] = env_value.strip()
                    index += 1
                continue
            steps[-1][key] = value
        index += 1
    return steps


def exercise_release_guard_wiring() -> int:
    """auto-release.yml withholds the SDK tag while a counter is pending.

    Runs the workflow step's own script against a stub manifest tool for both
    outcomes, then evaluates the tag step's SDK_SHOULD_TAG expression with the
    step's output, so a rewired condition fails here rather than tagging a
    pending revision."""
    steps = _workflow_steps(
        (ROOT / ".github/workflows/auto-release.yml").read_text(encoding="utf-8"))
    by_id = {step["id"]: step for step in steps if "id" in step}
    guard = by_id["capability_precheck"]
    tag = next(step for step in steps if step["name"] == "Create tags for moved surfaces")
    assert "steps.versions.outputs.sdk_should_tag == '1'" in guard["if"]
    assert "--require-assigned" in guard["run"]
    assert steps.index(guard) < steps.index(tag), "the guard must run before tagging"
    checks = 1

    expression = tag["SDK_SHOULD_TAG"].strip()
    assert expression.startswith("${{") and expression.endswith("}}")
    body = expression[3:-2]

    def should_tag(windows: str, capability: str, decided: str) -> str:
        python = (body.replace("steps.windows_precheck.outputs.block", repr(windows))
                  .replace("steps.capability_precheck.outputs.block", repr(capability))
                  .replace("steps.versions.outputs.sdk_should_tag", repr(decided))
                  .replace("||", " or ").replace("&&", " and "))
        return eval(python, {"__builtins__": {}}, {})  # noqa: S307 - literals only

    with tempfile.TemporaryDirectory(prefix="pulp-release-guard-") as temp:
        root = pathlib.Path(temp)
        tool = root / "tools/scripts/agent_capability_manifest.py"
        tool.parent.mkdir(parents=True)
        for exit_code, expected_block in ((1, "1"), (0, "0")):
            tool.write_text(f"import sys\nsys.exit({exit_code})\n", encoding="utf-8")
            output = root / "github_output"
            summary = root / "step_summary"
            output.write_text("", encoding="utf-8")
            result = subprocess.run(
                ["bash", "-c", guard["run"]], cwd=root, text=True, encoding="utf-8",
                capture_output=True,
                env={**os.environ, "GITHUB_OUTPUT": str(output),
                     "GITHUB_STEP_SUMMARY": str(summary), "SDK_AFTER": "9.9.9"})
            assert result.returncode == 0, result.stderr
            block = output.read_text(encoding="utf-8").strip().split("=")[-1]
            assert block == expected_block, (exit_code, block)
            assert should_tag("", block, "1") == ("0" if block == "1" else "1")
            checks += 1
    # The Windows guard still withholds on its own, and a "no tag" decision is
    # never turned into a tag.
    assert should_tag("1", "0", "1") == "0"
    assert should_tag("0", "0", "0") == "0"
    return checks + 1


def exercise_history_storage() -> int:
    """The stored-object layout keeps every entry's full material, verifiably.

    Covers the checked-in file itself, lossless conversion from the original
    inline layout, refusal of hand edits, and the size guard that keeps the
    file far below GitHub's 100 MB push limit."""
    checks = 0
    stored = capability_store.load_history(ROOT)
    text = capability_history.rendered_history(stored)
    assert stored["schema"] == capability_history.HISTORY_SCHEMA, stored["schema"]

    # The checked-in file is the exact rendering of the exact encoding of its
    # own entries, and every entry digest is the canonical digest of the full
    # material it expands to.
    entries = capability_history.history_entries(stored)
    assert len(entries) == len(stored["entries"]) >= 1
    for entry in entries:
        assert set(entry) == {"manifest", "surface", "entry_digest"}, set(entry)
        assert entry["entry_digest"] == surface.canonical_digest(
            {"manifest": entry["manifest"], "surface": entry["surface"]})
    assert capability_history.history_document(entries) == stored
    assert capability_history.rendered_history(stored) == text
    checks += 1

    # Size guard: the file stays far below GitHub's per-file limit.
    size = len(text.encode("utf-8"))
    assert size <= capability_history.HISTORY_SIZE_LIMIT_BYTES, (
        f"{capability_history.HISTORY_FILE} is {size} bytes, over the "
        f"{capability_history.HISTORY_SIZE_LIMIT_BYTES}-byte guard")
    limit = capability_history.HISTORY_SIZE_LIMIT_BYTES
    try:
        capability_history.HISTORY_SIZE_LIMIT_BYTES = size - 1
        expect_problem(
            capability_history.history_problems(
                stored, entries[-1]["manifest"], entries[-1]["surface"]),
            "-byte guard",
        )
    finally:
        capability_history.HISTORY_SIZE_LIMIT_BYTES = limit
    checks += 1

    # Conversion from the inline layout is lossless in both directions, and the
    # inline layout is still accepted as a protected base and as --write input.
    legacy = {"schema": capability_history.LEGACY_HISTORY_SCHEMA,
              "entries": copy.deepcopy(entries)}
    assert capability_history.history_entries(legacy) == entries
    assert capability_history.history_document(legacy["entries"]) == stored
    assert not capability_history.append_only_history_problems(legacy, stored)
    assert not capability_history.append_only_history_problems(stored, stored)
    last = entries[-1]
    assert capability_history.updated_history_entries(
        legacy, last["manifest"], last["surface"], last["manifest"], last["surface"],
        initial_bootstrap=False, migrate_unpublished=False) == entries
    expect_problem(
        capability_history.history_problems(legacy, last["manifest"], last["surface"]),
        "retired pulp.agent-capability-history.v1 layout",
    )
    checks += 1

    # Append-only still holds across layouts: dropping or reordering an entry
    # is refused, appending one is not.
    if len(entries) >= 2:
        expect_problem(
            capability_history.append_only_history_problems(
                legacy, capability_history.history_document(entries[1:])),
            "not append-only")
        swapped = [entries[1], entries[0], *entries[2:]]
        expect_problem(
            capability_history.append_only_history_problems(
                stored, capability_history.history_document(swapped)),
            "not append-only")
    grown_surface = copy.deepcopy(last["surface"])
    grown_surface["inventory_version"] += 1
    grown_surface["headers"][0]["fingerprint"] = "sha256:" + "c" * 64
    grown_entries = [*entries, capability_history.history_entry(
        last["manifest"], grown_surface)]
    grown = capability_history.history_document(grown_entries)
    assert not capability_history.append_only_history_problems(stored, grown)
    assert not capability_history.append_only_history_problems(legacy, grown)
    checks += 1

    # A one-header change stores a few small chunks, not the whole surface
    # again (the inline layout grew by the full material, ~0.75 MB).
    growth = (len(capability_history.rendered_history(grown).encode("utf-8"))
              - size)
    assert 0 < growth < 32 * 1024, growth
    checks += 1

    # Hand edits are refused. Each mutation keeps valid JSON.
    def problems(document: Any) -> list[str]:
        return capability_history.history_problems(
            document, last["manifest"], last["surface"])

    assert not [problem for problem in problems(stored)
                if "canonical" in problem or "object" in problem], problems(stored)
    key = next(k for k, node in stored["objects"].items()
               if isinstance(node, dict) and "fingerprint" in node)
    edited = copy.deepcopy(stored)
    edited["objects"][key]["fingerprint"] = "sha256:" + "d" * 64
    expect_problem(problems(edited), "not in canonical stored-object form")
    assert capability_history.append_only_history_problems(stored, edited)

    extra = copy.deepcopy(stored)
    extra["objects"]["sha256:" + "e" * 64] = {"unreferenced": True}
    expect_problem(problems(extra), "unreferenced objects")

    missing = copy.deepcopy(stored)
    del missing["objects"][key]
    expect_problem(problems(missing), "references a missing object")

    cyclic = copy.deepcopy(stored)
    cyclic["objects"][key] = {"$ref": key}
    expect_problem(problems(cyclic), "refers to itself")

    unknown = copy.deepcopy(stored)
    unknown["objects"][key] = {"$include": key}
    expect_problem(problems(unknown), "unknown marker")

    widened = copy.deepcopy(stored)
    widened["notes"] = "extra"
    expect_problem(problems(widened), "exactly schema, entries and objects")

    # Each structural refusal names its cause.
    referenced_by = {}
    for owner, node in stored["objects"].items():
        for marker_key in json.dumps(node).split('"$ref": "')[1:]:
            referenced_by.setdefault(marker_key.split('"', 1)[0], owner)
    concat_owner = next(k for k, node in stored["objects"].items()
                        if isinstance(node, dict) and set(node) == {"$concat"})
    merge_owner = next(k for k, node in stored["objects"].items()
                       if isinstance(node, dict) and set(node) == {"$merge"})
    dict_object = next(k for k, node in stored["objects"].items()
                       if isinstance(node, dict) and not any(m.startswith("$") for m in node))

    overlap = copy.deepcopy(stored)
    chunks = overlap["objects"][merge_owner]["$merge"]
    chunks.append(chunks[0])
    expect_problem(problems(overlap), "merge chunks overlap")

    extra_field = copy.deepcopy(stored)
    owner = referenced_by[key]
    extra_field["objects"][owner] = json.loads(
        json.dumps(extra_field["objects"][owner]).replace(
            '{"$ref": "%s"}' % key, '{"$ref": "%s", "note": 1}' % key))
    expect_problem(problems(extra_field), "reference has extra fields")

    scalar = copy.deepcopy(stored)
    scalar["objects"][key] = 5
    expect_problem(problems(scalar), "reference names a scalar")

    wrong_kind = copy.deepcopy(stored)
    wrong_kind["objects"][concat_owner]["$concat"][0] = dict_object
    expect_problem(problems(wrong_kind), "is not a list chunk")

    # Deep nesting is a named problem, never a RecursionError traceback.
    depth = capability_history._MAX_REFERENCE_DEPTH + 10
    chain = {"schema": capability_history.HISTORY_SCHEMA, "entries": ["k0"],
             "objects": {f"k{i}": {"$ref": f"k{i + 1}"} for i in range(depth)}}
    chain["objects"][f"k{depth}"] = {}
    expect_problem(problems(chain), "references nest deeper than")
    nested: Any = {}
    for _ in range(sys.getrecursionlimit() + 100):
        nested = [nested]
    deep = {"schema": capability_history.HISTORY_SCHEMA, "entries": ["k0"],
            "objects": {"k0": {"manifest": nested, "surface": {}}}}
    expect_problem(problems(deep), "nests too deeply")
    checks += 1

    # --write refuses an unreadable stored history with its cause, instead of
    # starting a fresh one that later fails as "not append-only".
    assert capability_history.stored_history_problems(None) == []
    assert capability_history.stored_history_problems(stored) == []
    assert capability_history.stored_history_problems(legacy) == []
    expect_problem(capability_history.stored_history_problems(missing),
                   "references a missing object")
    expect_problem(capability_history.stored_history_problems({"_invalid": "bad"}),
                   "is not valid JSON: bad")
    checks += 1

    # --check compares every entry file's text with its rendering, which
    # catches an edit that parses back to the honest document (a duplicated
    # object line).
    with tempfile.TemporaryDirectory(prefix="pulp-agent-history-text-") as temp:
        copy_root = pathlib.Path(temp)
        capability_store.replace_directory(
            copy_root, capability_store.HISTORY_DIR, capability_store.split_history(stored))
        assert capability_store.load_history(copy_root) == stored
        assert capability_store.layout_problems(copy_root, None, stored, None) == []
        entry_path = sorted((copy_root / capability_store.HISTORY_DIR).iterdir())[0]
        lines = entry_path.read_text(encoding="utf-8").splitlines(keepends=True)
        index = next(i for i, line in enumerate(lines)
                     if line.startswith('    "sha256:') and '": ' in line
                     and line.endswith(",\n"))
        duplicated = lines[:index + 1] + [lines[index]] + lines[index + 1:]
        entry_path.write_text("".join(duplicated), encoding="utf-8")
        assert capability_store.load_history(copy_root) == stored
        assert not [problem for problem in problems(stored)
                    if "canonical" in problem or "object" in problem]
        expect_problem(capability_store.layout_problems(copy_root, None, stored, None),
                       "is not in its rendered form")
    checks += 1

    reserved = copy.deepcopy(last)
    reserved["manifest"]["coverage"]["$ref"] = "x"
    try:
        capability_history.history_document([reserved])
    except capability_history.HistoryFormatError as error:
        assert "reserved '$' prefix" in str(error), error
    else:
        raise AssertionError("material with a '$' key was encoded")
    checks += 1
    return checks


def exercise_merge_group_protected_base() -> int:
    """A merge group is judged against the protected branch tip, not its queue
    parent, so a group queued behind an entry the branch never accepted cannot
    inherit that entry as authority."""
    checks = 0

    def git(cwd: pathlib.Path, *args: str) -> str:
        return subprocess.run(
            ["git", "-c", "commit.gpgsign=false", "-c", "user.email=t@example.com",
             "-c", "user.name=t", *args],
            cwd=cwd, text=True, encoding="utf-8", capture_output=True,
            check=True).stdout.strip()

    with tempfile.TemporaryDirectory(prefix="pulp-agent-merge-group-") as temp:
        base = pathlib.Path(temp)
        seed = base / "seed"
        seed.mkdir()
        git(seed, "init", "-q", "-b", "main")
        (seed / "a.txt").write_text("main\n", encoding="utf-8")
        git(seed, "add", "a.txt")
        git(seed, "commit", "-q", "-m", "main tip")
        main_tip = git(seed, "rev-parse", "HEAD")
        chain = []
        for entry in ("doomed entry", "entry behind it"):
            git(seed, "commit", "-q", "--allow-empty", "-m", entry)
            chain.append(git(seed, "rev-parse", "HEAD"))
        queue_parent, group_head = chain
        git(seed, "checkout", "-q", "--detach", main_tip)
        git(seed, "branch", "-q", "-f", "main", main_tip)
        git(seed, "branch", "-q", "queue", group_head)
        origin = base / "origin.git"
        subprocess.run(["git", "clone", "-q", "--bare", str(seed), str(origin)], check=True)

        # A shallow CI-style checkout of the group head, one commit deep, so
        # the protected tip starts out of reach.
        work = base / "work"
        subprocess.run(["git", "clone", "-q", "--depth=1", "--no-single-branch",
                        f"file://{origin}", str(work)], check=True)
        git(work, "fetch", "-q", "--depth=1", "origin", group_head)
        git(work, "checkout", "-q", "--detach", group_head)
        resolve = capability_history._merge_group_protected_base

        assert resolve(work, "refs/heads/main", queue_parent) == main_tip
        checks += 1
        # The event wiring: a merge_group event anchors at the protected tip,
        # and a pull_request event keeps its own base.sha.
        event_path = base / "event.json"
        held = {name: os.environ.get(name) for name in (
            "GITHUB_ACTIONS", "GITHUB_EVENT_PATH", "PULP_AGENT_CAPABILITY_BASE_REF")}
        os.environ.pop("PULP_AGENT_CAPABILITY_BASE_REF", None)
        os.environ["GITHUB_ACTIONS"] = "true"
        os.environ["GITHUB_EVENT_PATH"] = str(event_path)
        try:
            event_path.write_text(json.dumps({"merge_group": {
                "base_sha": queue_parent, "base_ref": "refs/heads/main"}}),
                encoding="utf-8")
            anchor = capability_history._resolve_protected_comparison(
                work, "origin/main").comparison_anchor
            assert anchor == main_tip, anchor
            event_path.write_text(json.dumps(
                {"pull_request": {"base": {"sha": queue_parent}}}), encoding="utf-8")
            anchor = capability_history._resolve_protected_comparison(
                work, "origin/main").comparison_anchor
            assert anchor == queue_parent, anchor
        finally:
            for name, value in held.items():
                if value is None:
                    os.environ.pop(name, None)
                else:
                    os.environ[name] = value
        checks += 2
        # Controls: no protected ref named, or one outside refs/heads, keeps
        # the queue parent, exactly as before.
        assert resolve(work, None, queue_parent) == queue_parent
        assert resolve(work, "main", queue_parent) == queue_parent
        checks += 2
        # Once the entry ahead has landed, its commit is the protected tip.
        git(origin, "update-ref", "refs/heads/main", queue_parent)
        assert resolve(work, "refs/heads/main", queue_parent) == queue_parent
        checks += 1
        # A protected tip the group does not build on is never adopted.
        git(seed, "checkout", "-q", "--detach", main_tip)
        git(seed, "commit", "-q", "--allow-empty", "-m", "unrelated tip")
        stray = git(seed, "rev-parse", "HEAD")
        git(seed, "push", "-q", str(origin), f"{stray}:refs/heads/main", "--force")
        assert resolve(work, "refs/heads/main", queue_parent) == queue_parent
        checks += 1
    return checks


def exercise_pull_request_merge_parent() -> int:
    """A pull_request run is judged against the main tip its merge ref was
    built on, so a protected commit that landed after the event cannot read as
    the branch's own unrecorded addition, while a parent the protected branch
    never accepted is not adopted."""
    checks = 0

    def git(cwd: pathlib.Path, *args: str) -> str:
        return subprocess.run(
            ["git", "-c", "commit.gpgsign=false", "-c", "user.email=t@example.com",
             "-c", "user.name=t", *args],
            cwd=cwd, text=True, encoding="utf-8", capture_output=True,
            check=True).stdout.strip()

    with tempfile.TemporaryDirectory(prefix="pulp-agent-pr-merge-parent-") as temp:
        base = pathlib.Path(temp)
        seed = base / "seed"
        seed.mkdir()
        git(seed, "init", "-q", "-b", "main")
        (seed / "a.txt").write_text("main\n", encoding="utf-8")
        git(seed, "add", "a.txt")
        git(seed, "commit", "-q", "-m", "event base")
        event_base = git(seed, "rev-parse", "HEAD")
        git(seed, "checkout", "-q", "-b", "pr")
        git(seed, "commit", "-q", "--allow-empty", "-m", "pr head")
        pr_head = git(seed, "rev-parse", "HEAD")
        git(seed, "checkout", "-q", "main")
        git(seed, "commit", "-q", "--allow-empty", "-m", "landed after the event")
        main_tip = git(seed, "rev-parse", "HEAD")
        git(seed, "checkout", "-q", "--detach", main_tip)
        git(seed, "merge", "-q", "--no-ff", "-m", "merge ref", pr_head)
        merge = git(seed, "rev-parse", "HEAD")
        git(seed, "checkout", "-q", "main")
        origin = base / "origin.git"
        subprocess.run(["git", "clone", "-q", "--bare", str(seed), str(origin)], check=True)
        work = base / "work"
        subprocess.run(["git", "clone", "-q", "--depth=1", "--no-single-branch",
                        f"file://{origin}", str(work)], check=True)
        git(work, "fetch", "-q", "--depth=1", "origin", merge)
        git(work, "checkout", "-q", "--detach", merge)
        resolve = capability_history._pull_request_merge_parent

        def event(base_sha: str, head_sha: str = pr_head) -> dict:
            return {"base": {"sha": base_sha, "ref": "main"}, "head": {"sha": head_sha}}

        assert resolve(work, event(event_base), event_base) == main_tip
        checks += 1
        # Controls: an event already at the merge parent, a head the merge does
        # not contain, and an event with no head keep the event base.
        assert resolve(work, event(main_tip), main_tip) == main_tip
        assert resolve(work, event(event_base, main_tip), event_base) == event_base
        assert resolve(work, {"base": {"sha": event_base, "ref": "main"}}, event_base) == event_base
        checks += 3
        # A checkout of the PR head itself is no merge ref.
        git(work, "fetch", "-q", "--depth=1", "origin", pr_head)
        git(work, "checkout", "-q", "--detach", pr_head)
        assert resolve(work, event(event_base), event_base) == event_base
        git(work, "checkout", "-q", "--detach", merge)
        checks += 1
        # A merge parent the protected branch does not hold is never adopted.
        git(seed, "checkout", "-q", "--detach", event_base)
        git(seed, "commit", "-q", "--allow-empty", "-m", "unrelated tip")
        stray = git(seed, "rev-parse", "HEAD")
        git(seed, "push", "-q", str(origin), f"{stray}:refs/heads/main", "--force")
        assert resolve(work, event(event_base), event_base) == event_base
        checks += 1
    return checks


def exercise_offline_render_headers() -> int:
    headers = {
        row["include"]: row for row in capability_store.load_surface(ROOT)["headers"]
    }
    includes = ("pulp/audio/audio_facts.hpp", "pulp/audio/render_gate.hpp")
    for include in includes:
        assert include in headers, f"missing public surface entry for {include}"
        assert headers[include]["disposition"] == "infrastructure", include
        assert headers[include]["capability_keys"] == [], include
        assert REVIEWED_MINIMAL_TARGETS[include] == "Pulp::audio", include
    return len(includes)


def main() -> int:
    checks = exercise_offline_render_headers()
    result = run("--json")
    assert result.returncode == 0, result.stderr
    canonical = json.loads(result.stdout)
    checks += exercise_manifest_mutations(canonical)
    checks += exercise_evolution(canonical)
    checks += exercise_surface_mutations()

    with tempfile.TemporaryDirectory(prefix="pulp-agent-stale-") as temp:
        stale = pathlib.Path(temp) / "agent-capabilities.json"
        stale.write_text(json.dumps({**canonical, "capabilities": canonical["capabilities"][:-1]}))
        result = run("--check", "--snapshot", str(stale))
        assert result.returncode != 0 and "STALE" in result.stderr, result.stderr
        checks += 1

    checks += exercise_compatibility(canonical)
    checks += exercise_base_drift()
    checks += exercise_counters_assigned_at_land(canonical)
    checks += exercise_independent_branches_merge_cleanly(canonical)
    checks += exercise_single_writer_recording(canonical)
    checks += exercise_history_storage()
    checks += exercise_release_guard_wiring()
    checks += exercise_authority_navigation()
    checks += exercise_merge_group_protected_base()
    checks += exercise_pull_request_merge_parent()
    print(f"agent-capabilities: {checks} negative/evolution/surface/compatibility checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
