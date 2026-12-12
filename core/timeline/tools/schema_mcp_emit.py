#!/usr/bin/env python3
"""Generate timeline MCP tool definitions from the schema manifest.

This is a deterministic projection of
core/timeline/schema/timeline_schema.json into the fixed ten-operation MCP
surface. The operation set is an engine API decision; its drift-sensitive type
vocabularies come from the manifest:

  * project_open lists every Document-domain type;
  * command_apply constrains its envelope to Command-domain types;
  * validate lists every Diagnostic-domain type.

The generator reads the committed manifest rather than linking the timeline
library, preserving the repository's registry -> manifest -> surface ownership
chain. Output is canonical compact JSON with a trailing newline.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

_THIS = Path(__file__).resolve()
_REPO_ROOT = _THIS.parents[3]
DEFAULT_MANIFEST = _REPO_ROOT / "core" / "timeline" / "schema" / "timeline_schema.json"
CONCEPTS = _REPO_ROOT / "core" / "interchange" / "capabilities" / "concepts.json"

GENERATOR_ID = "schema-mcp-emit"
MAX_COMPILED_SAMPLE_RATE = 768_000
MAX_TAIL_FRAMES = 4_294_967_295
TOOL_DEFS_VERSION = 1


class ManifestError(RuntimeError):
    """Raised when the manifest cannot produce a valid MCP projection."""


def _domain_type_names(defs: dict, domain: str) -> list[str]:
    names: list[str] = []
    for schema_name, type_def in defs.items():
        if not isinstance(schema_name, str) or not isinstance(type_def, dict):
            raise ManifestError("manifest $defs must map string names to objects")
        type_domain = type_def.get("x-pulp-domain", "Document")
        if not isinstance(type_domain, str):
            raise ManifestError(f"{schema_name!r} has a non-string x-pulp-domain")
        if type_domain == domain:
            names.append(schema_name)
    return sorted(names)


def _project_property() -> dict:
    return {
        "type": "string",
        "description": "Path to a timeline project document, or the inline project JSON.",
    }


def _sample_rate_property() -> dict:
    return {
        "type": "integer",
        "minimum": 1,
        "maximum": MAX_COMPILED_SAMPLE_RATE,
        "description": "Render sample rate in Hz. Defaults to 48000.",
    }


def _tail_frames_property() -> dict:
    return {
        "type": "integer",
        "minimum": 0,
        "maximum": MAX_TAIL_FRAMES,
        "description": (
            "Extra frames rendered after the region ends, capturing a ringing "
            "delay, reverb, or release instead of cutting it. Defaults to 0, "
            "which ends the file exactly at the region end."
        ),
    }


def _interchange_concepts() -> list[str]:
    try:
        document = json.loads(CONCEPTS.read_bytes())
    except (OSError, json.JSONDecodeError) as exc:
        raise ManifestError(f"interchange concept authority is unreadable: {exc}") from exc
    entries = document.get("concepts") if isinstance(document, dict) else None
    if not isinstance(entries, list):
        raise ManifestError("interchange concept authority has no concepts array")
    names = [entry.get("id") for entry in entries if isinstance(entry, dict)]
    if any(not isinstance(name, str) or not name for name in names) or len(names) != len(entries):
        raise ManifestError("interchange concept ids must be non-empty strings")
    if len(set(names)) != len(names) or not names or names[0] != "unknown":
        raise ManifestError("interchange concept ids must be unique and begin with unknown")
    return names[1:]


def _session_property() -> dict:
    return {
        "type": "string",
        "minLength": 1,
        "description": "Session identifier returned by pulp_timeline_project_open.",
    }


def _writer_profile_property() -> dict:
    # Deliberately an open string rather than an enum. The profile names are
    # owned by the tools/timeline writer boundary, which already refuses an
    # unknown name as a usage error; restating the list here would put the
    # authoritative copy in the lower layer and let the two drift.
    return {
        "type": "string",
        "minLength": 1,
        "description": (
            "Writer authority to register under, by name. Defaults to the "
            "non-destructive proposal profile; an unknown name is refused rather "
            "than downgraded."
        ),
    }


def _idempotency_key_property() -> dict:
    # An open string for the same reason writer_profile is: the key is the
    # caller's own retry token and only has to be stable across that caller's
    # retries. The session layer owns what a repeat means; constraining the
    # shape here would only reject keys the lower layer would have honoured.
    return {
        "type": "string",
        "minLength": 1,
        "description": (
            "Caller-chosen retry token. Reapplying with the same key and the same "
            "commands returns the original result instead of applying them twice; "
            "the same key with different commands is refused as a collision. "
            "Omitting it makes every call a fresh apply."
        ),
    }


def _expected_revision_property() -> dict:
    return {
        "type": "integer",
        "minimum": 0,
        "description": (
            "Document revision the caller last read. The apply is refused as stale "
            "if the document has moved on since, so a write cannot silently land on "
            "top of another writer's. Omitting it applies against the current "
            "revision unconditionally."
        ),
    }


def _command_envelope(command_types: list[str]) -> dict:
    type_name_schema = {"type": "string", "not": {}}
    if command_types:
        type_name_schema = {"type": "string", "enum": command_types}
    return {
        "type": "object",
        "properties": {
            "type_name": type_name_schema,
            "version": {"type": "integer", "minimum": 1},
            "data": {"type": "object"},
        },
        "required": ["data", "type_name", "version"],
        "additionalProperties": False,
    }


def _input_schema(properties: dict, required: list[str]) -> dict:
    return {
        "type": "object",
        "properties": properties,
        "required": required,
        "additionalProperties": False,
    }


def render_input_schema() -> dict:
    return _input_schema(
        {
            "project": _project_property(),
            "output": {
                "type": "string",
                "description": "Destination WAV path, or a new directory when stems is true.",
            },
            "stems": {
                "type": "boolean",
                "default": False,
                "description": "Publish master.wav and track-<id>.wav files together.",
            },
            "sample_rate": _sample_rate_property(),
            "tail_frames": _tail_frames_property(),
            "start_tick": {
                "type": "integer",
                "minimum": 0,
                "description": "Inclusive region start in ticks. Defaults to 0.",
            },
            "end_tick": {
                "type": "integer",
                "minimum": 0,
                "description": "Exclusive region end in ticks. Defaults to the sequence end.",
            },
        },
        ["output", "project"],
    )


def generate(manifest: dict) -> str:
    defs = manifest.get("$defs")
    if not isinstance(defs, dict):
        raise ManifestError("manifest has no $defs object")
    if not defs:
        raise ManifestError("manifest $defs is empty")

    manifest_version = manifest.get("x-pulp-manifest-version", 1)
    if not isinstance(manifest_version, int) or isinstance(manifest_version, bool):
        raise ManifestError("manifest version must be an integer")

    command_types = _domain_type_names(defs, "Command")
    diagnostic_types = _domain_type_names(defs, "Diagnostic")
    document_types = _domain_type_names(defs, "Document")
    loss_concepts = _interchange_concepts()

    tools = [
        {
            "name": "pulp_timeline_project_open",
            "description": "Open a timeline project document and return its parsed, validated state.",
            "inputSchema": _input_schema(
                {
                    "project": _project_property(),
                    "writer_profile": _writer_profile_property(),
                },
                ["project"],
            ),
            "x-pulp-operation": "project.open",
            "x-pulp-document-types": document_types,
        },
        {
            "name": "pulp_timeline_command_apply",
            "description": (
                "Apply an ordered list of typed timeline commands to a project source or "
                "open session. "
                "The command vocabulary is the API; each command is a manifest-derived envelope."
            ),
            "inputSchema": _input_schema(
                {
                    "project": _project_property(),
                    "session_id": _session_property(),
                    "writer_profile": _writer_profile_property(),
                    "idempotency_key": _idempotency_key_property(),
                    "expected_revision": _expected_revision_property(),
                    "commands": {
                        "type": "array",
                        "minItems": 1,
                        "items": _command_envelope(command_types),
                    },
                },
                ["commands"],
            ),
            "x-pulp-operation": "command.apply",
            "x-pulp-command-types": command_types,
        },
        {
            "name": "pulp_timeline_diff",
            "description": (
                "Return the precise dirty set and before/after revisions for the latest "
                "successful transition in an open timeline session."
            ),
            "inputSchema": _input_schema({"session_id": _session_property()}, ["session_id"]),
            "x-pulp-operation": "session.diff",
        },
        {
            "name": "pulp_timeline_undo",
            "description": "Undo the newest closed edit group in an open timeline session.",
            "inputSchema": _input_schema({"session_id": _session_property()}, ["session_id"]),
            "x-pulp-operation": "session.undo",
        },
        {
            "name": "pulp_timeline_redo",
            "description": "Redo the newest undone edit group in an open timeline session.",
            "inputSchema": _input_schema({"session_id": _session_property()}, ["session_id"]),
            "x-pulp-operation": "session.redo",
        },
        {
            "name": "pulp_timeline_validate",
            "description": "Validate a project and return structured diagnostics.",
            "inputSchema": _input_schema({"project": _project_property()}, ["project"]),
            "x-pulp-operation": "project.validate",
            "x-pulp-diagnostic-types": diagnostic_types,
        },
        {
            "name": "pulp_timeline_explain",
            "description": (
                "Compile a project and dump the playback program "
                "(renderers, cursors, arbitration, PDC offsets) as structured JSON."
            ),
            "inputSchema": _input_schema(
                {
                    "project": _project_property(),
                    "sample_rate": _sample_rate_property(),
                },
                ["project"],
            ),
            "x-pulp-operation": "project.explain",
        },
        {
            "name": "pulp_timeline_render",
            "description": "Offline-render a project to a master WAV or a directory of stems.",
            "inputSchema": render_input_schema(),
            "x-pulp-operation": "project.render",
        },
        {
            "name": "pulp_timeline_export",
            "description": (
                "Export a timeline project to a new atomic artifact. DAWproject output is a "
                "standard .dawproject ZIP; SMF output is an artifact directory. "
                "Loss must be accepted by exact concept id; there is no blanket override."
            ),
            "inputSchema": _input_schema(
                {
                    "project": _project_property(),
                    "format": {"type": "string", "enum": ["dawproject", "smf"]},
                    "output": {
                        "type": "string",
                        "description": (
                            "New destination path; use a .dawproject file for DAWproject or a "
                            "directory for SMF. It must not exist."
                        ),
                    },
                    "accept_losses": {
                        "type": "array",
                        "uniqueItems": True,
                        "items": {"type": "string", "enum": loss_concepts},
                        "description": "Exact interchange concepts explicitly accepted as loss.",
                    },
                    "plan_only": {
                        "type": "boolean",
                        "description": (
                            "Return the canonical loss manifest and required consent without "
                            "writing or publishing artifacts."
                        ),
                    },
                },
                ["format", "project"],
            )
            | {
                "oneOf": [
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
                ]
            },
            "x-pulp-operation": "project.export",
            "x-pulp-loss-concepts": loss_concepts,
        },
        {
            "name": "pulp_timeline_import",
            "description": (
                "Import an SMF file or standard .dawproject ZIP into a new atomic directory "
                "containing canonical project.json and sealed media."
            ),
            "inputSchema": _input_schema(
                {
                    "input": {
                        "type": "string",
                        "description": "SMF file or .dawproject ZIP path.",
                    },
                    "format": {"type": "string", "enum": ["dawproject", "smf"]},
                    "output": {
                        "type": "string",
                        "description": "New destination directory; it must not exist.",
                    },
                },
                ["format", "input", "output"],
            ),
            "x-pulp-operation": "project.import",
        },
    ]

    tools[1]["inputSchema"]["oneOf"] = [
        {"required": ["project"], "not": {"required": ["session_id"]}},
        {"required": ["session_id"], "not": {"required": ["project"]}},
    ]

    document = {
        "x-pulp-generator": GENERATOR_ID,
        "x-pulp-manifest-version": TOOL_DEFS_VERSION,
        "x-pulp-schema-manifest-version": manifest_version,
        "x-pulp-source": "timeline_schema.json",
        "tools": tools,
    }
    return json.dumps(document, sort_keys=True, separators=(",", ":"), ensure_ascii=False) + "\n"


def _load_manifest(path: Path) -> dict:
    try:
        data = json.loads(path.read_bytes())
    except FileNotFoundError as exc:
        raise ManifestError(f"manifest not found: {path}") from exc
    except json.JSONDecodeError as exc:
        raise ManifestError(f"manifest is not valid JSON ({path}): {exc}") from exc
    if not isinstance(data, dict):
        raise ManifestError(f"manifest root is not an object: {path}")
    return data


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    parser.add_argument("--out", type=Path, default=None)
    args = parser.parse_args(argv)

    try:
        text = generate(_load_manifest(args.manifest))
    except ManifestError as exc:
        print(f"schema-mcp-emit: {exc}", file=sys.stderr)
        return 2

    data = text.encode("utf-8")
    if args.out is None:
        sys.stdout.buffer.write(data)
    else:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(data)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
