#!/usr/bin/env python3
"""Tests for schema_js_emit.py and the JS-facade drift gate.

Covers what a projection surface must prove:

  * determinism — two emissions from one manifest are byte-identical;
  * completeness — every manifest `$defs` type becomes a frozen descriptor and
    every field becomes a field entry in the committed module;
  * kind mapping — each SchemaValueKind (and a `$ref`) projects to the expected
    JS runtime type;
  * confirm-the-failure — the shared drift gate PASSES when the committed module
    matches a fresh emission and FAILS (nonzero) when it is mutated, otherwise
    the gate proves nothing.

Runs without a C++ build: the generator is a pure function of the JSON manifest.
If `node` is available it additionally proves the emitted module parses, imports,
and is deeply frozen; otherwise that leg is skipped (not failed).
"""

from __future__ import annotations

import argparse
import json
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import schema_js_emit as gen

_THIS = Path(__file__).resolve()
_TOOLS_DIR = _THIS.parent
_REPO_ROOT = _THIS.parents[3]
_GENERATOR = _TOOLS_DIR / "schema_js_emit.py"
_MANIFEST = _REPO_ROOT / "core/timeline/schema/timeline_schema.json"
_ARTIFACT = _REPO_ROOT / "core/timeline/schema/timeline_facade.js"
_DRIFT_CHECK = _REPO_ROOT / "tools/scripts/schema_drift_check.py"


def _run_gate(artifact: Path, *, capture_output: bool = True) -> int:
    """Run the shared drift gate against `artifact`, generating from `_MANIFEST`."""
    emit_cmd = " ".join(
        shlex.quote(p)
        for p in [sys.executable, str(_GENERATOR), "--manifest", str(_MANIFEST)]
    )
    cmd = [
        sys.executable,
        str(_DRIFT_CHECK),
        "--artifact",
        str(artifact),
        "--emit-cmd",
        emit_cmd,
    ]
    return subprocess.run(cmd, capture_output=capture_output).returncode


_CALL_TEST = """
import assert from "node:assert/strict";
const {createTimelineFacade} = await import(process.argv[1]);
const request = {project: "saved.json", output: "stems", stems: true,
                 start_tick: 2940, end_tick: 17640, tail_frames: 73};
const receipt = Object.freeze({ok: true});
let calls = 0;
const timeline = createTimelineFacade((name, args) => {
    assert.equal(name, "pulp_timeline_render");
    assert.deepEqual(args, request);
    ++calls;
    return receipt;
});
assert.equal(await timeline.project.render(request), receipt);
assert.equal(calls, 1);
"""

_RENDER_PARITY = """
import assert from "node:assert/strict";
import {spawnSync} from "node:child_process";
import {existsSync, readFileSync, readdirSync} from "node:fs";
import {dirname, join} from "node:path";

const [facade, mcp, project, cppOutput, cliOutput, jsOutput, cppReceipt, cliReceipt] =
    process.argv.slice(1);
const {createTimelineFacade, timelineRenderInputSchema} = await import(facade);
const timeline = createTimelineFacade((name, args) => {
    const requests = [
        {id: 1, method: "tools/list"},
        {id: 2, method: "tools/call", params: {name, arguments: args}},
    ].map(request => JSON.stringify({jsonrpc: "2.0", ...request})).join("\\n") + "\\n";
    const result = spawnSync(mcp, [], {
        input: requests, encoding: "utf8", timeout: 30000, maxBuffer: 4 * 1024 * 1024,
    });
    assert.ifError(result.error);
    assert.equal(result.status, 0, result.stderr);
    const replies = result.stdout.trim().split("\\n").map(line => JSON.parse(line));
    const list = replies.find(reply => reply.id === 1);
    assert.ok(list?.result, `missing tools/list result: ${JSON.stringify(list)}`);
    const tool = list.result.tools.find(tool => tool.name === name);
    assert.ok(tool, `MCP did not register ${name}`);
    assert.deepEqual(tool.inputSchema, timelineRenderInputSchema);
    const reply = replies.find(reply => reply.id === 2);
    assert.ok(reply?.result, `missing tools/call result: ${JSON.stringify(reply)}`);
    return reply.result;
});

const receipt = await timeline.project.render({
    project, output: jsOutput, stems: true, start_tick: 2940, end_tick: 17640, tail_frames: 73,
});
assert.equal(receipt.isError, undefined, JSON.stringify(receipt));
const expected = JSON.parse(cppReceipt);
assert.equal(expected.ok, true);
assert.equal(expected.output, cppOutput);
assert.deepEqual(JSON.parse(cliReceipt), {...expected, output: cliOutput});
assert.deepEqual(receipt.structuredContent, {...expected, output: jsOutput});
const files = ["master.wav", "track-10.wav", "track-3.wav", "track-6.wav"];
for (const output of [cppOutput, cliOutput, jsOutput]) {
    assert.deepEqual(readdirSync(output).sort(), files, output);
}
for (const file of files) {
    const bytes = readFileSync(join(cppOutput, file));
    assert.deepEqual(readFileSync(join(cliOutput, file)), bytes, `CLI ${file}`);
    assert.deepEqual(readFileSync(join(jsOutput, file)), bytes, `JavaScript over MCP ${file}`);
}

const refusedOutput = join(dirname(jsOutput), "js-late");
const refused = await timeline.project.render({
    project, output: refusedOutput, stems: true,
    start_tick: 4000000000, end_tick: 4000002940, tail_frames: 73,
});
assert.equal(refused.isError, true);
assert.equal(refused.structuredContent.ok, false);
assert.equal(refused.structuredContent.error.stage, "render_work_too_long");
assert.equal(existsSync(refusedOutput), false);
"""


def _run_node(node: str, script: str, *args: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        module = Path(tmp) / "timeline_facade.mjs"
        module.write_text(gen.generate(json.loads(_MANIFEST.read_bytes())), encoding="utf-8")
        subprocess.run(
            [node, "--input-type=module", "-e", script, module.as_uri(), *args],
            check=True,
            timeout=90,
        )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--artifact", type=Path, default=_ARTIFACT)
    parser.add_argument("--check-drift", action="store_true")
    parser.add_argument("--render-call", metavar="NODE")
    parser.add_argument(
        "--render-parity", nargs=8, metavar="ARG",
        help="node, pulp-mcp, project, C++ output, CLI output, JS output, C++ receipt, CLI receipt",
    )
    args = parser.parse_args()
    if args.check_drift:
        return _run_gate(args.artifact, capture_output=False)
    if args.render_call:
        _run_node(args.render_call, _CALL_TEST)
        return 0
    if args.render_parity:
        node, *inputs = args.render_parity
        _run_node(node, _RENDER_PARITY, *inputs)
        return 0

    failures: list[str] = []

    def check(name: str, condition: bool) -> None:
        if condition:
            print(f"ok - {name}")
        else:
            failures.append(name)
            print(f"not ok - {name}")

    manifest = json.loads(_MANIFEST.read_bytes())
    defs = manifest["$defs"]

    # --- determinism -------------------------------------------------------
    first = gen.generate(manifest)
    second = gen.generate(manifest)
    check("two emissions are byte-identical", first == second)
    check("emission is non-empty", bool(first))
    check("emission ends with a single trailing newline", first.endswith("\n") and not first.endswith("\n\n"))

    # --- completeness against the committed artifact -----------------------
    artifact = args.artifact.resolve()
    committed = artifact.read_text()
    check("committed artifact matches a fresh emission", committed == first)
    check(
        "the facade projects the host render request",
        all(token in first for token in (
            "export const timelineRenderInputSchema",
            '"stems": Object.freeze({',
            '"start_tick": Object.freeze({',
            '"end_tick": Object.freeze({',
            '"tail_frames": Object.freeze({',
        )),
    )

    all_types = True
    all_fields = True
    for schema_name, type_def in defs.items():
        # The schema name appears as a frozen descriptor key and in the sorted
        # name list; both use the raw string literal.
        if committed.count(json.dumps(schema_name)) < 2:
            all_types = False
        for field_name in type_def.get("properties", {}):
            if f"name: {json.dumps(field_name)}," not in committed:
                all_fields = False
    check("every manifest type is projected to a descriptor", all_types)
    check("every manifest field is projected to a field entry", all_fields)

    # --- kind mapping (synthetic manifest exercising every kind + $ref) ----
    synthetic = {
        "x-pulp-manifest-version": 1,
        "$defs": {
            "pulp.test.target": {
                "type": "object",
                "properties": {"flag": {"type": "boolean", "x-pulp-kind": "Boolean"}},
            },
            "pulp.test.all_kinds": {
                "type": "object",
                "x-pulp-domain": "Document",
                "x-pulp-current-version": 2,
                "properties": {
                    "b": {"type": "boolean", "x-pulp-kind": "Boolean"},
                    "u32": {"type": "integer", "x-pulp-kind": "U32"},
                    "i64": {"type": "string", "x-pulp-kind": "I64String"},
                    "u64": {"type": "string", "x-pulp-kind": "U64String"},
                    "s": {"type": "string", "x-pulp-kind": "String"},
                    "obj": {"type": "object", "x-pulp-kind": "Object"},
                    "arr": {"type": "array", "x-pulp-kind": "Array"},
                    "ref_obj": {
                        "type": "object",
                        "x-pulp-kind": "Object",
                        "$ref": "#/$defs/pulp.test.target",
                    },
                },
                "required": ["b", "u32"],
            },
        },
    }
    expect_js_type = {
        "b": "boolean",
        "u32": "number",
        "i64": "string",
        "u64": "string",
        "s": "string",
        "obj": "object",
        "arr": "array",
        "ref_obj": "object",
    }
    props = synthetic["$defs"]["pulp.test.all_kinds"]["properties"]
    required = set(synthetic["$defs"]["pulp.test.all_kinds"]["required"])
    for field_name, want in expect_js_type.items():
        obj = gen._field_object(field_name, props[field_name], required)
        check(f"kind maps {field_name!r} -> jsType {want!r}", f'jsType: "{want}"' in obj)
    # A $ref field records the referenced schema type.
    check(
        "$ref field records the referenced type",
        'ref: "pulp.test.target"' in gen._field_object("ref_obj", props["ref_obj"], required),
    )
    # Required vs optional.
    check("required field marked required: true", "required: true" in gen._field_object("b", props["b"], required))
    check("non-required field marked required: false", "required: false" in gen._field_object("s", props["s"], required))

    # Empty-props type emits an empty frozen field array.
    empty_js = gen.generate(
        {"x-pulp-manifest-version": 1, "$defs": {"pulp.test.empty": {"type": "object", "properties": {}}}}
    )
    check("empty type emits an empty frozen field array", "fields: Object.freeze([])," in empty_js)

    # --- confirm-the-failure via the shared drift gate ---------------------
    check("gate PASSES when committed artifact is in sync", _run_gate(artifact) == 0)
    with tempfile.TemporaryDirectory() as tmp:
        mutated = Path(tmp) / "timeline_facade.js"
        mutated.write_text(committed + "// drift\n")
        check("gate FAILS when committed artifact is mutated", _run_gate(mutated) == 1)

    # --- optional: prove the emitted module parses + is frozen (node) ------
    node = shutil.which("node")
    if node is None:
        print("ok - node runtime check skipped (node not installed)")
    else:
        _run_node(node, _CALL_TEST)
        script = (
            "import { timelineRenderInputSchema, timelineSchema, timelineSchemaTypeNames } from %s;"
            "const names = timelineSchemaTypeNames;"
            "const render = timelineRenderInputSchema;"
            "const ok = names.length > 0"
            " && render.properties.stems.type === 'boolean'"
            " && render.properties.stems.default === false"
            " && render.properties.start_tick.type === 'integer'"
            " && render.properties.end_tick.minimum === 0"
            " && !render.required.includes('stems')"
            " && Object.isFrozen(render.properties.stems)"
            " && names.every(n => timelineSchema[n] && timelineSchema[n].schemaType === n)"
            " && Object.isFrozen(timelineSchema)"
            " && names.every(n => Object.isFrozen(timelineSchema[n])"
            "    && Object.isFrozen(timelineSchema[n].fields));"
            "process.exit(ok ? 0 : 1);"
        ) % json.dumps(artifact.as_uri())
        rc = subprocess.run([node, "--input-type=module", "-e", script], capture_output=True).returncode
        check("emitted module parses, imports, and is deeply frozen (node)", rc == 0)

    if failures:
        print(f"\nFAILED: {len(failures)} case(s): {', '.join(failures)}", file=sys.stderr)
        return 1
    print("\nall schema_js_emit cases passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
