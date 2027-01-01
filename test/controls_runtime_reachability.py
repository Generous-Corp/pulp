#!/usr/bin/env python3
"""Exercise the six documented offline CLI routes and their three MCP tools."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def digest(path: Path) -> str:
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def run_cli(binary: Path, root: Path, args: list[str], expected_exit: int) -> str:
    result = subprocess.run(
        [str(binary), *args], cwd=root, capture_output=True, text=True,
        encoding="utf-8", timeout=30, check=False,
        env={**os.environ, "PULP_UPDATE_CHECK_DISABLED": "1"},
    )
    require(result.returncode == expected_exit,
            f"pulp {' '.join(args)}: exit {result.returncode}, expected {expected_exit}; "
            f"stdout={result.stdout!r}, stderr={result.stderr!r}")
    output = result.stdout + result.stderr
    require("unknown command" not in output.lower(), f"unknown CLI route: {args}")
    return result.stdout


def tool_text(response: dict) -> str:
    require("error" not in response, f"JSON-RPC error: {response}")
    result = response.get("result")
    require(isinstance(result, dict), f"missing tool result: {response}")
    return "\n".join(item.get("text", "") for item in result.get("content", [])
                     if isinstance(item, dict))


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--mcp", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    args = parser.parse_args()
    cli, mcp, root = args.cli.resolve(), args.mcp.resolve(), args.root.resolve()
    require(cli.is_file() and mcp.is_file(), "configured CLI/MCP binary is missing")
    print(f"configured CLI: {cli} sha256={digest(cli)}")
    print(f"configured MCP: {mcp} sha256={digest(mcp)}")
    abilities = [json.loads(path.read_text(encoding="utf-8")) for path in sorted(
        (root / "docs" / "abilities").glob("*/*.yaml"))]
    expected = {"audio render", "audio validate doctor", "graph catalog", "graph render",
                "music drum hit", "music rules check"}
    selected = {ability["command"]: ability for ability in abilities
                if ability.get("command") in expected}
    require(set(selected) == expected, f"offline ability set changed: {set(selected)}")

    with tempfile.TemporaryDirectory(prefix="pulp-controls-reachability-") as td:
        missing = str(Path(td) / "missing-input.wav")
        missing_graph = str(Path(td) / "missing-graph.pat")
        missing_rules = str(Path(td) / "missing-rules.json")
        # Each command is invoked as a nested verb, rather than reading its help text.
        require("offline scenario render" in run_cli(cli, root, ["audio", "render", "--help"], 0),
                "audio render did not reach its help handler")
        loudness = json.loads(run_cli(cli, root,
            ["audio", "validate", "doctor", missing, "--loudness", "--json"], 2))
        require("integrated_lufs" in json.dumps(loudness), "loudness handler not reached")
        json.loads(run_cli(cli, root, ["graph", "catalog"], 0))
        graph = json.loads(run_cli(cli, root, ["graph", "render", missing_graph, "--json"], 1))
        require(graph.get("code") == "FileUnreadable", f"graph render route: {graph}")
        require("pulp music drum hit" in run_cli(cli, root,
            ["music", "drum", "hit", "--help"], 0), "drum handler not reached")
        rules = json.loads(run_cli(cli, root,
            ["music", "rules", "check", missing_rules, "--json"], 1))
        require(rules.get("code") == "file_unreadable", f"music rules route: {rules}")

        requests = [{"jsonrpc": "2.0", "id": 1, "method": "tools/list"}]
        calls = [
            ("pulp_audio_render", {}),
            ("pulp_audio_validate", {"operation": "loudness", "file": missing}),
            ("pulp_graph", {"operation": "catalog"}),
            ("pulp_graph", {"operation": "render", "path": missing_graph}),
        ]
        requests.extend({"jsonrpc": "2.0", "id": index, "method": "tools/call",
                         "params": {"name": name, "arguments": params}}
                        for index, (name, params) in enumerate(calls, 2))
        env = {**os.environ, "PULP_BUILD_DIR": str(args.build_dir.resolve()),
               "PULP_UPDATE_CHECK_DISABLED": "1"}
        env.pop("PULP_CLI_PATH", None)
        result = subprocess.run(
            [str(mcp)], input="".join(json.dumps(request) + "\n" for request in requests),
            cwd=root, capture_output=True, text=True, encoding="utf-8", timeout=60,
            check=False, env=env,
        )
        require(result.returncode == 0, f"MCP exited {result.returncode}: {result.stderr}")
        responses = [json.loads(line) for line in result.stdout.splitlines() if line]
        by_id = {response.get("id"): response for response in responses}
        require(set(by_id) == set(range(1, 6)), f"MCP responses missing: {by_id}")
        listed = {tool["name"] for tool in by_id[1]["result"]["tools"]}
        require({name for name, _ in calls} <= listed, f"tools/list missing: {listed}")
        render_text = tool_text(by_id[2])
        require("plugin is required" in render_text, f"audio render handler: {render_text}")
        loudness_text = tool_text(by_id[3])
        require("Unsupported operation" not in loudness_text and "loudness" in loudness_text.lower(),
                f"loudness operation handler: {loudness_text}")
        catalog = tool_text(by_id[4])
        require("path is required" not in catalog and "Error:" not in catalog,
                f"pathless graph catalog refused: {catalog}")
        json.loads(catalog)
        graph_text = tool_text(by_id[5])
        require("path is required" not in graph_text and graph_text,
                f"graph render handler: {graph_text}")
    print("controls reachability: 6 CLI routes, 3 listed MCP tools, 4 tools/call requests passed")


if __name__ == "__main__":
    try:
        main()
    except (AssertionError, ValueError, KeyError, subprocess.TimeoutExpired) as exc:
        print(f"controls reachability: FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
