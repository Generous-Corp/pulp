#!/usr/bin/env python3
"""Exercise the six documented offline CLI routes and their three MCP tools."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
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


def make_audio_in_graph(path: Path) -> None:
    """Same two-channel audio_in -> gain -> audio_out shape as test_cli_shellout.cpp."""
    nodes = [
        {"id": 1, "type": "audio_in", "name": "in", "num_input_ports": 0,
         "num_output_ports": 2, "gain": 1},
        {"id": 2, "type": "gain", "name": "trim", "num_input_ports": 2,
         "num_output_ports": 2, "gain": 0.5},
        {"id": 3, "type": "audio_out", "name": "out", "num_input_ports": 2,
         "num_output_ports": 0, "gain": 1},
    ]
    connections = [
        {"source_node": source, "source_port": port, "dest_node": destination,
         "dest_port": port, "feedback": False, "midi": False,
         "automation": False, "audio_rate_modulation": False, "sidechain": False}
        for source, destination in ((1, 2), (2, 3)) for port in (0, 1)
    ]
    path.write_text(json.dumps({"format_version": 1, "nodes": nodes,
                                "connections": connections}), encoding="utf-8")


def check_cli_graph_render(stdout: str) -> None:
    try:
        report = json.loads(stdout)
    except ValueError as exc:
        raise AssertionError(f"graph render did not return JSON: {stdout!r}") from exc
    require(report.get("code") == "missing_input", f"graph render route: {report}")


def check_mcp_graph_render(response: dict) -> None:
    result = response.get("result")
    require(isinstance(result, dict) and result.get("isError") is True,
            f"graph render did not return an MCP error result: {response}")
    content = tool_text(response)
    try:
        report = json.loads(content)
    except ValueError as exc:
        raise AssertionError(f"MCP graph render route did not return JSON: {content!r}") from exc
    require(report.get("code") == "missing_input", f"MCP graph render route: {report}")


def stage_matched_cli(cli: Path, stage: Path, env: dict[str, str]) -> Path | None:
    """Stage one eligible CLI and record its invocations on POSIX."""
    entry = stage / "tools" / "cli" / ("pulp-cpp.exe" if os.name == "nt" else "pulp-cpp")
    entry.parent.mkdir(parents=True)
    if os.name == "nt":
        shutil.copy2(cli, entry)
        require(digest(entry) == digest(cli), "staged child CLI differs from configured CLI")
        env["PATH"] = str(cli.parent) + os.pathsep + env.get("PATH", "")
        marker = None
    else:
        marker = stage.parent / "child-cli-invocations.txt"
        entry.write_text("#!/bin/sh\nprintf '%s\\n' \"$*\" >> " +
                         shlex.quote(str(marker)) + "\nexec " +
                         shlex.quote(str(cli)) + ' "$@"\n', encoding="utf-8")
        entry.chmod(0o755)
    require(sum(1 for path in stage.rglob("*") if path.is_file()) == 1,
            "MCP child CLI stage has more than one eligible product")
    env["PULP_BUILD_DIR"] = str(stage)
    print(f"MCP child CLI: sole staged entry {entry} -> configured {cli}")
    return marker


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--mcp", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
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
        graph_path = Path(td) / "audio-in.pulpgraph"
        make_audio_in_graph(graph_path)
        missing_rules = str(Path(td) / "missing-rules.json")
        # Each command is invoked as a nested verb, rather than reading its help text.
        require("offline scenario render" in run_cli(cli, root, ["audio", "render", "--help"], 0),
                "audio render did not reach its help handler")
        loudness = json.loads(run_cli(cli, root,
            ["audio", "validate", "doctor", missing, "--loudness", "--json"], 2))
        require("integrated_lufs" in json.dumps(loudness), "loudness handler not reached")
        json.loads(run_cli(cli, root, ["graph", "catalog"], 0))
        check_cli_graph_render(run_cli(cli, root,
            ["graph", "render", str(graph_path), "--json"], 2))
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
            ("pulp_graph", {"operation": "render", "path": str(graph_path)}),
        ]
        requests.extend({"jsonrpc": "2.0", "id": index, "method": "tools/call",
                         "params": {"name": name, "arguments": params}}
                        for index, (name, params) in enumerate(calls, 2))
        env = {**os.environ, "PULP_UPDATE_CHECK_DISABLED": "1"}
        env.pop("PULP_CLI_PATH", None)
        child_marker = stage_matched_cli(cli, Path(td) / "matched-cli", env)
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
        check_mcp_graph_render(by_id[5])
        if child_marker is not None:
            require(child_marker.is_file(), "MCP never selected the matched child CLI")
            invocations = child_marker.read_text(encoding="utf-8").splitlines()
            require(any("graph catalog" in invocation for invocation in invocations) and
                    any("graph render" in invocation for invocation in invocations),
                    f"MCP graph calls did not use the matched child CLI: {invocations}")
    print("controls reachability: 6 CLI routes, 3 listed MCP tools, 4 tools/call requests passed")


if __name__ == "__main__":
    try:
        main()
    except (AssertionError, ValueError, KeyError, subprocess.TimeoutExpired) as exc:
        print(f"controls reachability: FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
