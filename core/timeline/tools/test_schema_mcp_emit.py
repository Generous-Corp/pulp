#!/usr/bin/env python3
"""Tests for schema_mcp_emit.py and its shared drift gate."""

from __future__ import annotations

import importlib.util
import json
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

_THIS = Path(__file__).resolve()
_TOOLS_DIR = _THIS.parent
_REPO_ROOT = _THIS.parents[3]
_GENERATOR = _TOOLS_DIR / "schema_mcp_emit.py"
_MANIFEST = _REPO_ROOT / "core" / "timeline" / "schema" / "timeline_schema.json"
_ARTIFACT = _REPO_ROOT / "core" / "timeline" / "schema" / "timeline_mcp_tools.json"
_DRIFT_CHECK = _REPO_ROOT / "tools" / "scripts" / "schema_drift_check.py"


def _load_generator():
    spec = importlib.util.spec_from_file_location("schema_mcp_emit", _GENERATOR)
    module = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(module)
    return module


gen = _load_generator()


def _run_gate(artifact: Path) -> int:
    emit_cmd = " ".join(
        shlex.quote(part)
        for part in [sys.executable, str(_GENERATOR), "--manifest", str(_MANIFEST)]
    )
    return subprocess.run(
        [
            sys.executable,
            str(_DRIFT_CHECK),
            "--artifact",
            str(artifact),
            "--emit-cmd",
            emit_cmd,
        ],
        capture_output=True,
    ).returncode


def _tool(document: dict, name: str) -> dict:
    return next(tool for tool in document["tools"] if tool["name"] == name)


def main() -> int:
    failures: list[str] = []

    def check(name: str, condition: bool) -> None:
        print(f"{'ok' if condition else 'not ok'} - {name}")
        if not condition:
            failures.append(name)

    manifest = json.loads(_MANIFEST.read_bytes())
    first = gen.generate(manifest)
    second = gen.generate(manifest)
    committed = _ARTIFACT.read_text()
    document = json.loads(first)

    check("two emissions are byte-identical", first == second)
    check("emission ends with one newline", first.endswith("\n") and not first.endswith("\n\n"))
    check("committed artifact matches a fresh emission", committed == first)

    expected_names = [
        "pulp_timeline_project_open",
        "pulp_timeline_command_apply",
        "pulp_timeline_diff",
        "pulp_timeline_undo",
        "pulp_timeline_redo",
        "pulp_timeline_validate",
        "pulp_timeline_explain",
        "pulp_timeline_render",
        "pulp_timeline_export",
        "pulp_timeline_import",
    ]
    check("surface has exactly the ten operations", [tool["name"] for tool in document["tools"]] == expected_names)
    check(
        "every operation carries a closed object input schema",
        all(
            tool["inputSchema"]["type"] == "object"
            and tool["inputSchema"]["additionalProperties"] is False
            for tool in document["tools"]
        ),
    )
    explain_rate = _tool(document, "pulp_timeline_explain")["inputSchema"]["properties"][
        "sample_rate"
    ]
    render_rate = _tool(document, "pulp_timeline_render")["inputSchema"]["properties"][
        "sample_rate"
    ]
    check(
        "explain and render expose the same supported sample-rate override",
        explain_rate == render_rate
        and explain_rate["minimum"] == 1
        and explain_rate["maximum"] == gen.MAX_COMPILED_SAMPLE_RATE,
    )

    render_tail = _tool(document, "pulp_timeline_render")["inputSchema"]["properties"].get(
        "tail_frames"
    )
    check(
        "render exposes the tail as an explicit bounded integer option",
        render_tail is not None
        and render_tail["type"] == "integer"
        and render_tail["minimum"] == 0
        and render_tail["maximum"] == gen.MAX_TAIL_FRAMES,
    )
    check(
        "the tail stays optional, so an unflagged render keeps its current length",
        "tail_frames" not in _tool(document, "pulp_timeline_render")["inputSchema"]["required"],
    )
    check(
        "render is the only operation carrying a tail",
        [
            tool["name"]
            for tool in document["tools"]
            if "tail_frames" in tool["inputSchema"]["properties"]
        ]
        == ["pulp_timeline_render"],
    )
    render_schema = _tool(document, "pulp_timeline_render")["inputSchema"]
    stems = render_schema["properties"].get("stems", {})
    check(
        "render accepts an optional boolean stems flag with a master-only default",
        stems.get("type") == "boolean"
        and stems.get("default") is False
        and "stems" not in render_schema["required"]
        and "new directory" in render_schema["properties"]["output"]["description"],
    )
    check(
        "render tick bounds are optional non-negative integers",
        all(
            render_schema["properties"].get(name, {}).get("type") == "integer"
            and render_schema["properties"][name]["minimum"] == 0
            and name not in render_schema["required"]
            for name in ("start_tick", "end_tick")
        ),
    )

    defs = manifest["$defs"]
    expected_documents = sorted(
        name
        for name, type_def in defs.items()
        if type_def.get("x-pulp-domain", "Document") == "Document"
    )
    project_open = _tool(document, "pulp_timeline_project_open")
    check(
        "project-open vocabulary contains every document type",
        project_open["x-pulp-document-types"] == expected_documents,
    )

    command_apply = _tool(document, "pulp_timeline_command_apply")
    command_name_schema = command_apply["inputSchema"]["properties"]["commands"]["items"]["properties"]["type_name"]
    expected_commands = sorted(
        name
        for name, type_def in defs.items()
        if type_def.get("x-pulp-domain", "Document") == "Command"
    )
    expected_command_schema = (
        {"type": "string", "enum": expected_commands}
        if expected_commands
        else {"type": "string", "not": {}}
    )
    check(
        "command vocabulary contains every command type",
        command_apply["x-pulp-command-types"] == expected_commands
        and command_name_schema == expected_command_schema,
    )
    check(
        "command versions exclude the invalid zero identity",
        command_apply["inputSchema"]["properties"]["commands"]["items"]["properties"]["version"]["minimum"]
        == 1,
    )
    check(
        "command batches exclude empty transactions",
        command_apply["inputSchema"]["properties"]["commands"]["minItems"] == 1,
    )
    check(
        "command apply requires exactly one project source",
        command_apply["inputSchema"]["oneOf"]
        == [
            {"required": ["project"], "not": {"required": ["session_id"]}},
            {"required": ["session_id"], "not": {"required": ["project"]}},
        ],
    )
    writer_profile_tools = [
        name
        for name in ["pulp_timeline_project_open", "pulp_timeline_command_apply"]
        if "writer_profile" in _tool(document, name)["inputSchema"]["properties"]
    ]
    check(
        "the writer-authority argument is declared on both writer-registering tools",
        writer_profile_tools
        == ["pulp_timeline_project_open", "pulp_timeline_command_apply"],
    )
    check(
        "the writer-authority argument is an open string, not a duplicated enum",
        all(
            _tool(document, name)["inputSchema"]["properties"]["writer_profile"].get("type")
            == "string"
            and "enum"
            not in _tool(document, name)["inputSchema"]["properties"]["writer_profile"]
            for name in writer_profile_tools
        ),
    )
    check(
        "the writer-authority argument stays optional so the safe default applies",
        all(
            "writer_profile" not in _tool(document, name)["inputSchema"]["required"]
            for name in writer_profile_tools
        ),
    )
    apply_properties = command_apply["inputSchema"]["properties"]
    check(
        "the retry token and the read revision are declared on session applies",
        "idempotency_key" in apply_properties and "expected_revision" in apply_properties,
    )
    check(
        "the retry token is an open string, because the caller owns its shape",
        apply_properties["idempotency_key"].get("type") == "string"
        and apply_properties["idempotency_key"].get("minLength") == 1
        and "enum" not in apply_properties["idempotency_key"],
    )
    check(
        "the read revision is a non-negative integer, matching the document counter",
        apply_properties["expected_revision"].get("type") == "integer"
        and apply_properties["expected_revision"].get("minimum") == 0,
    )
    check(
        "both retry controls stay optional so an unkeyed apply is still the default",
        "idempotency_key" not in command_apply["inputSchema"]["required"]
        and "expected_revision" not in command_apply["inputSchema"]["required"],
    )
    check(
        "operations that hold no session record do not accept the retry controls",
        all(
            "idempotency_key" not in _tool(document, name)["inputSchema"]["properties"]
            and "expected_revision"
            not in _tool(document, name)["inputSchema"]["properties"]
            for name in [
                "pulp_timeline_project_open",
                "pulp_timeline_diff",
                "pulp_timeline_undo",
                "pulp_timeline_redo",
                "pulp_timeline_validate",
                "pulp_timeline_explain",
                "pulp_timeline_render",
                "pulp_timeline_export",
                "pulp_timeline_import",
            ]
        ),
    )

    check(
        "operations that register no writer do not accept a writer authority",
        all(
            "writer_profile" not in _tool(document, name)["inputSchema"]["properties"]
            for name in [
                "pulp_timeline_diff",
                "pulp_timeline_undo",
                "pulp_timeline_redo",
                "pulp_timeline_validate",
                "pulp_timeline_explain",
                "pulp_timeline_render",
                "pulp_timeline_export",
                "pulp_timeline_import",
            ]
        ),
    )

    check(
        "iteration operations require an open session",
        all(
            _tool(document, name)["inputSchema"]["required"] == ["session_id"]
            for name in ["pulp_timeline_diff", "pulp_timeline_undo", "pulp_timeline_redo"]
        ),
    )

    no_commands = json.loads(
        gen.generate(
            {
                "x-pulp-manifest-version": 1,
                "$defs": {
                    "pulp.test.document": {
                        "x-pulp-domain": "Document",
                        "properties": {},
                    }
                },
            }
        )
    )
    no_command_apply = _tool(no_commands, "pulp_timeline_command_apply")
    no_command_schema = no_command_apply["inputSchema"]["properties"]["commands"]["items"]["properties"]["type_name"]
    check(
        "empty command vocabulary uses an MCP-compatible reject-all schema",
        no_command_schema == {"type": "string", "not": {}},
    )
    check(
        "command-envelope property schemas are object-valued",
        all(
            isinstance(schema, dict)
            for schema in no_command_apply["inputSchema"]["properties"]["commands"]["items"]["properties"].values()
        ),
    )

    synthetic = {
        "x-pulp-manifest-version": 7,
        "$defs": {
            "pulp.test.document": {"x-pulp-domain": "Document", "properties": {}},
            "pulp.test.command.z": {"x-pulp-domain": "Command", "properties": {}},
            "pulp.test.command.a": {"x-pulp-domain": "Command", "properties": {}},
            "pulp.test.diagnostic": {"x-pulp-domain": "Diagnostic", "properties": {}},
        },
    }
    grown = json.loads(gen.generate(synthetic))
    grown_apply = _tool(grown, "pulp_timeline_command_apply")
    grown_enum = grown_apply["inputSchema"]["properties"]["commands"]["items"]["properties"]["type_name"]["enum"]
    check(
        "command vocabulary is manifest-derived and sorted",
        grown_enum == ["pulp.test.command.a", "pulp.test.command.z"]
        and grown_apply["x-pulp-command-types"] == grown_enum,
    )
    check(
        "diagnostic vocabulary is manifest-derived",
        _tool(grown, "pulp_timeline_validate")["x-pulp-diagnostic-types"]
        == ["pulp.test.diagnostic"],
    )
    check(
        "document vocabulary is manifest-derived",
        _tool(grown, "pulp_timeline_project_open")["x-pulp-document-types"]
        == ["pulp.test.document"],
    )
    check("source manifest version is carried", grown["x-pulp-schema-manifest-version"] == 7)

    export_tool = _tool(document, "pulp_timeline_export")
    concept_authority = json.loads(gen.CONCEPTS.read_bytes())
    expected_loss_concepts = [entry["id"] for entry in concept_authority["concepts"]][1:]
    check(
        "export loss consent enum is derived from the committed concept authority",
        export_tool["x-pulp-loss-concepts"] == expected_loss_concepts
        and export_tool["inputSchema"]["properties"]["accept_losses"]["items"]["enum"]
        == expected_loss_concepts
        and "unknown" not in expected_loss_concepts,
    )
    check(
        "export consent is per-concept and has no blanket flag",
        export_tool["inputSchema"]["properties"]["accept_losses"]["uniqueItems"] is True
        and "force" not in export_tool["inputSchema"]["properties"],
    )
    check(
        "export plan-only is an optional strict boolean",
        export_tool["inputSchema"]["properties"]["plan_only"] == {
            "type": "boolean",
            "description": (
                "Return the canonical loss manifest and required consent without "
                "writing or publishing artifacts."
            ),
        }
        and "plan_only" not in export_tool["inputSchema"]["required"]
        and export_tool["inputSchema"]["required"] == ["format", "project"],
    )
    check(
        "export schema separates outputless planning from publication",
        export_tool["inputSchema"]["oneOf"]
        == [
            {
                "properties": {"plan_only": {"const": True}},
                "required": ["plan_only"],
                "not": {
                    "anyOf": [
                        {"required": ["output"]},
                        {"required": ["accept_losses"]},
                    ]
                },
            },
            {
                "properties": {"plan_only": {"const": False}},
                "required": ["output"],
            },
        ],
    )
    check(
        "import documents the packaged DAWproject boundary",
        ".dawproject ZIP" in _tool(document, "pulp_timeline_import")["description"]
        and _tool(document, "pulp_timeline_import")["inputSchema"]["properties"]["format"]["enum"]
        == ["dawproject", "smf"],
    )

    check("gate passes for the committed artifact", _run_gate(_ARTIFACT) == 0)
    with tempfile.TemporaryDirectory() as tmp:
        mutated = Path(tmp) / "timeline_mcp_tools.json"
        mutated.write_text(committed + "drift\n")
        check("gate fails for a mutated artifact", _run_gate(mutated) == 1)

    try:
        gen.generate({"$defs": {}})
    except gen.ManifestError:
        empty_failed = True
    else:
        empty_failed = False
    check("empty manifest fails closed", empty_failed)

    if failures:
        print(f"\nFAILED: {len(failures)} case(s): {', '.join(failures)}", file=sys.stderr)
        return 1
    print("\nall schema_mcp_emit cases passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
