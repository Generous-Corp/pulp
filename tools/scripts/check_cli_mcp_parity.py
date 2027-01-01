#!/usr/bin/env python3
"""CLI ↔ MCP parity check.

Closes part 2 of issue #1997: when a new top-level CLI command lands in
the C++ command tables or the Rust front-end enum, the developer should
consciously decide whether to expose it via MCP (``tools/mcp/pulp_mcp.cpp``).
Today we have no forcing function and the surface has drifted.

This script is a structural invariant gate, mirroring
``cli_sync_check.py``, ``skill_sync_check.py``, and the versioning gate:

- Parse the CLI command set from ``tools/cli/pulp_cli.cpp`` plus Rust-native
  commands in ``experimental/pulp-rs/src/main.rs``
- Parse the MCP tool set from ``tools/mcp/pulp_mcp.cpp``
- Diff the two sets against ``tools/scripts/cli_mcp_parity_baseline.json``
- Fail in ``--mode=report`` when a NEW gap appears (CLI command added
  without either an MCP tool of the same name OR an explicit baseline
  allow-list entry).
- Hint mode (``--mode=hint``) is advisory — runs in the
  ``cli-plugin-sync`` PostToolUse hook so agents see drift early.

Naming convention: hyphenated CLI command ``import-design`` ↔
underscored MCP tool name ``pulp_import_design``. The baseline file
keeps the CLI form (hyphenated) on the ``cli_only`` side and the MCP
form (underscored, with ``pulp_`` prefix) on the ``mcp_only`` side.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

from cli_command_inventory import extract_rust_commands_from_main as extract_rust_commands
from cli_sync_check import extract_yaml_commands


# ── Constants ────────────────────────────────────────────────────────────


# Aliases / hidden compatibility commands from pulp_cli.cpp that should not
# count toward parity. Mirrors the suppression list in cli_sync_check.py.
HIDDEN_CLI_ALIASES = {"add-component", "install"}

# Package-manager and tool-registry commands that ship as part of the
# package-manager surface. They live in a separate dispatch lane and do
# not need MCP exposure (the package-manager surface is its own UX).
# Listed here rather than in the baseline to keep the baseline focused
# on top-level commands.
PACKAGE_MANAGER_COMMANDS = {
    "remove",
    "list",
    "search",
    "update",
    "suggest",
    "target",
}

# Usage pseudo-commands do not represent an MCP exposure decision.
PARITY_EXCLUDED_COMMANDS = PACKAGE_MANAGER_COMMANDS | {"help"}

# These existing offline commands have agent-facing descriptions. Keep the
# description, CLI help, reference example, MCP projection, and control ruling
# together as the command surface changes.
OFFLINE_ABILITY_FILES = (
    "audio/render.yaml",
    "audio/validate-loudness.yaml",
    "graph/catalog.yaml",
    "graph/render.yaml",
    "music/drum-hit.yaml",
    "music/rules-check.yaml",
)

CLI_ROUTE_REQUIREMENTS = {
    "audio render": (
        ("tools/cli/cmd_audio.cpp", r'if\s*\(args\[0\]\s*==\s*"render"\)\s*\{\s*return\s+cmd_audio_render\('),
    ),
    "audio validate doctor": (
        ("tools/cli/cmd_audio.cpp", r'if\s*\(args\[0\]\s*==\s*"validate"\)\s*\{\s*return\s+cmd_audio_validate\('),
        ("tools/cli/cmd_audio_validate.cpp", r'if\s*\(verb\s*==\s*"doctor"\)\s*return\s+run_doctor\(tail\)'),
        ("tools/cli/cmd_audio_validate.cpp", r'if\s*\(std::any_of\(args\.begin\(\),\s*args\.end\(\),\s*loudness_option\)\)\s*return\s+run_loudness\(args\)'),
    ),
    "graph catalog": (
        ("tools/cli/cmd_graph.cpp", r'if\s*\(op\s*==\s*"catalog"\)\s*\{\s*std::cout\s*<<\s*pulp::host::GraphPatchCatalog\{\}\.to_json\(\)'),
    ),
    "graph render": (
        ("tools/cli/cmd_graph.cpp", r'if\s*\(op\s*==\s*"render"\)\s*return\s+render_graph\('),
    ),
    "music drum hit": (
        ("tools/cli/cmd_music.cpp", r'if\s*\(args\[0\]\s*==\s*"drum"\s*&&\s*args\.size\(\)\s*>=\s*2\s*&&\s*args\[1\]\s*==\s*"hit"\)\s*return\s+cmd_music_drum_hit\(args\)'),
    ),
    "music rules check": (
        ("tools/cli/cmd_music.cpp", r'if\s*\(args\[0\]\s*==\s*"rules"\s*&&\s*args\.size\(\)\s*>=\s*2\s*&&\s*args\[1\]\s*==\s*"check"\)\s*return\s+cmd_music_rules_check\(args\)'),
    ),
}

CLI_TOP_LEVEL_HANDLERS = {"audio": "cmd_audio", "graph": "cmd_graph", "music": "cmd_music"}
MCP_HANDLERS = {
    "pulp_audio_render": ("handle_audio_render", "tools/mcp/mcp_audio_tools.cpp"),
    "pulp_audio_validate": ("handle_audio_validate", "tools/mcp/mcp_audio_tools.cpp"),
    "pulp_graph": ("pulp_mcp::handle_graph", "tools/mcp/mcp_tools.cpp"),
}


# ── Repo helpers ─────────────────────────────────────────────────────────


def find_repo_root(start: Path | None = None) -> Path | None:
    """Walk upward from ``start`` (default: cwd) to a Pulp repo root."""
    d = (start or Path.cwd()).resolve()
    while d != d.parent:
        if (d / "CMakeLists.txt").exists() and (d / "core").exists():
            return d
        d = d.parent
    return None


# ── CLI parsing ──────────────────────────────────────────────────────────


def extract_cli_commands(cli_cpp: Path) -> set[str]:
    """Return the set of user-visible command names from ``pulp_cli.cpp``.

    Three sources, mirroring the runtime dispatch order:

    1. The three structured tables: ``commands[]``, ``script_commands[]``,
       ``binary_commands[]``.
    2. Special-case ``if (command == "X")`` dispatches at the bottom of
       ``main()`` (e.g. ``add``, ``audit``, ``tool``, package-manager
       commands).
    3. The ``handle`` / ``cmd_*`` aliases — skipped, not user-facing.

    Hidden compatibility aliases (``add-component``, ``install``) are
    suppressed so they don't count toward the parity surface.
    """
    if not cli_cpp.exists():
        return set()

    content = cli_cpp.read_text(encoding="utf-8")
    names: set[str] = set()

    def add_table(table_name: str) -> None:
        m = re.search(
            rf"static const \w+ {table_name}\[\] = \{{(?P<body>.*?)\n\}};",
            content,
            re.DOTALL,
        )
        if not m:
            return
        for entry in re.finditer(
            r'^\s*\{"(\w[\w-]*)"', m.group("body"), re.MULTILINE
        ):
            names.add(entry.group(1))

    for table in ("commands", "script_commands", "binary_commands"):
        add_table(table)

    for entry in re.finditer(r'if\s*\(\s*command\s*==\s*"(\w[\w-]*)"\s*\)', content):
        names.add(entry.group(1))

    return names - HIDDEN_CLI_ALIASES


def extract_repo_cli_commands(repo: Path, cli_cpp: Path | None = None) -> set[str]:
    """Return the installed CLI command surface for the repo."""
    cpp_source = cli_cpp or (repo / "tools" / "cli" / "pulp_cli.cpp")
    rust_source = repo / "experimental" / "pulp-rs" / "src" / "main.rs"
    return extract_cli_commands(cpp_source) | extract_rust_commands(rust_source)


# ── MCP parsing ──────────────────────────────────────────────────────────


def extract_mcp_tools(mcp_cpp: Path) -> set[str]:
    """Return the set of MCP tool names registered in ``pulp_mcp.cpp``.

    Looks for ``"name":"pulp_<x>"`` JSON entries inside the
    ``tools_list_json()`` block (the source of truth advertised over
    ``tools/list``).
    """
    if not mcp_cpp.exists():
        return set()
    content = mcp_cpp.read_text(encoding="utf-8")
    tools = set(re.findall(r'"name"\s*:\s*"(pulp_\w+)"', content))

    repo = mcp_cpp.parent.parent.parent
    timeline_artifact = repo / "core" / "timeline" / "schema" / "timeline_mcp_tools.json"
    if timeline_artifact.exists():
        document = json.loads(timeline_artifact.read_text(encoding="utf-8"))
        generated_tools = document.get("tools", [])
        tools.update(
            tool["name"]
            for tool in generated_tools
            if isinstance(tool, dict)
            and isinstance(tool.get("name"), str)
            and tool["name"].startswith("pulp_")
        )
    return tools


def check_offline_abilities(repo: Path) -> list[str]:
    """Check documented offline command coverage without claiming broker authority."""
    # Small extractor fixtures do not carry the complete command inventory.
    # A source checkout with command help or a CLI reference must carry it.
    if not any((repo / path).exists() for path in (
        "docs/reference/cli.md", "tools/cli/cmd_audio.cpp", "tools/cli/cmd_graph.cpp"
    )):
        return []

    errors: list[str] = []
    ability_root = repo / "docs" / "abilities"
    expected = set(OFFLINE_ABILITY_FILES)
    actual = {str(path.relative_to(ability_root)) for path in ability_root.glob("*/*.yaml")}
    for missing in sorted(expected - actual):
        errors.append(f"missing ability description: {missing}")

    def source_text(relative: str, field: str, ability: str) -> str:
        path = (repo / relative).resolve()
        if not path.is_relative_to(repo.resolve()) or not path.is_file():
            errors.append(f"{ability}: {field} source missing or outside repo: {relative}")
            return ""
        return path.read_text(encoding="utf-8")

    inventory_path = repo / "docs" / "status" / "cli-commands.yaml"
    inventory_text = source_text("docs/status/cli-commands.yaml", "CLI inventory", "all")
    inventory_commands = extract_yaml_commands(repo) if inventory_path.is_file() else set()
    cli_commands = extract_repo_cli_commands(repo)
    if not inventory_commands:
        errors.append("CLI inventory is missing or empty")
    if not cli_commands:
        errors.append("CLI registration inventory is empty")
    for name in sorted(cli_commands - inventory_commands):
        errors.append(f"CLI command missing from full inventory: {name}")
    for name in sorted(inventory_commands - cli_commands):
        errors.append(f"inventory command has no CLI registration: {name}")

    cli_entry = source_text("tools/cli/pulp_cli.cpp", "CLI command table", "all")
    command_table = re.search(
        r"static const Command commands\[\] = \{(.*?)\n\};", cli_entry, re.DOTALL
    )
    command_table_text = command_table.group(1) if command_table else ""
    if not command_table or "return commands[i].handler(args);" not in cli_entry:
        errors.append("CLI command table dispatch missing")

    def inventory_has_route(command: str) -> bool:
        parent, _, child = command.partition(" ")
        block = re.search(
            rf"^  - name: {re.escape(parent)}[ \t]*$(.*?)(?=^  - name: |\Z)",
            inventory_text, re.MULTILINE | re.DOTALL,
        )
        if not block:
            return False
        item = "operation" if parent == "graph" else child
        return re.search(rf"^      - name: {re.escape(item)}[ \t]*$", block.group(1), re.MULTILINE) is not None

    def registered_handler(parent: str) -> bool:
        start = re.search(rf'\{{\s*"{re.escape(parent)}"\s*,', command_table_text)
        if not start:
            return False
        end = command_table_text.find("},", start.start())
        if end < 0:
            return False
        row = command_table_text[start.start():end + 1]
        return re.search(rf"\b{CLI_TOP_LEVEL_HANDLERS[parent]}\s*\}}", row) is not None

    mcp_source = source_text("tools/mcp/pulp_mcp.cpp", "MCP registration", "all")
    for relative in sorted(expected & actual):
        try:
            ability = json.loads((ability_root / relative).read_text(encoding="utf-8"))
            command = ability["command"]
            example = ability["example"]
            help_row = ability["help"]
            reference = ability["reference"]
            mcp = ability["mcp"]
            control = ability["control"]
            if not isinstance(command, str) or not example.startswith(f"pulp {command} "):
                errors.append(f"{relative}: example does not call its command")
            if not ability.get("id") or not ability.get("summary") or not ability.get("intents"):
                errors.append(f"{relative}: id, summary, and intents are required")
            parent = command.split(" ", 1)[0]
            if command not in CLI_ROUTE_REQUIREMENTS or parent not in CLI_TOP_LEVEL_HANDLERS:
                errors.append(f"{relative}: command has no checked CLI route: {command}")
            else:
                if not registered_handler(parent):
                    errors.append(f"{relative}: CLI command table handler missing: {parent}")
                if not inventory_has_route(command):
                    errors.append(f"{relative}: command missing from CLI inventory: {command}")
                for path, route in CLI_ROUTE_REQUIREMENTS[command]:
                    if re.search(route, source_text(path, "CLI dispatch", relative), re.DOTALL) is None:
                        errors.append(f"{relative}: CLI subcommand dispatch missing: {command}")
            help_text = source_text(help_row["path"], "help", relative)
            if help_row["marker"] not in help_text:
                errors.append(f"{relative}: CLI help marker missing")
            reference_text = source_text(reference["path"], "reference", relative)
            if reference["marker"] not in reference_text or example not in reference_text:
                errors.append(f"{relative}: reference example or marker missing")
            if mcp is None:
                if not ability.get("mcp_reason"):
                    errors.append(f"{relative}: CLI-only ruling missing")
            else:
                name = mcp["tool"]
                handler_spec = MCP_HANDLERS.get(name)
                descriptor = next(
                    (line for line in mcp_source.splitlines() if f'{{"name":"{name}"' in line),
                    "",
                )
                if not descriptor:
                    errors.append(f"{relative}: MCP tools/list descriptor missing: {name}")
                else:
                    match = re.search(r'R"JSON\((\{.*\}),\)JSON"', descriptor)
                    if not match:
                        errors.append(f"{relative}: MCP descriptor cannot be parsed: {name}")
                    else:
                        listed = json.loads(match.group(1))
                        if listed.get("name") != name:
                            errors.append(f"{relative}: MCP tools/list name mismatch: {name}")
                        operation = mcp.get("operation")
                        if operation and operation not in (
                            listed.get("inputSchema", {}).get("properties", {})
                            .get("operation", {}).get("enum", [])
                        ):
                            errors.append(f"{relative}: MCP operation not listed: {operation}")
                if not handler_spec:
                    errors.append(f"{relative}: MCP tool has no checked handler: {name}")
                else:
                    handler, path = handler_spec
                    dispatch = rf'else\s+if\s*\(name\s*==\s*"{re.escape(name)}"\)\s*result\s*=\s*{re.escape(handler)}\(args_json\);'
                    if re.search(dispatch, mcp_source) is None:
                        errors.append(f"{relative}: MCP dispatch missing: {name}")
                    handler_name = handler.rsplit("::", 1)[-1]
                    handler_source = source_text(path, "MCP handler", relative)
                    if re.search(rf"std::string\s+{handler_name}\s*\(const\s+std::string&\s+params_json\)\s*\{{", handler_source) is None:
                        errors.append(f"{relative}: MCP operation handler missing: {handler_name}")
                    operation = mcp.get("operation")
                    if name == "pulp_audio_validate" and operation:
                        branch = rf'if\s*\(operation\s*==\s*"{re.escape(operation)}"\)\s*return\s+validate_{re.escape(operation)}\(params,\s*file\);'
                        if re.search(branch, handler_source) is None:
                            errors.append(f"{relative}: MCP operation handler missing: {operation}")
                    if name == "pulp_graph" and operation:
                        if (f'op != "{operation}"' not in handler_source or
                            "shell_quote(op)" not in handler_source or
                            'exec_with_status(command + " 2>&1")' not in handler_source):
                            errors.append(f"{relative}: MCP operation handler missing: {operation}")
                        if operation == "render" and re.search(
                            r'if\s*\(op\s*==\s*"render"\)\s*\{\s*const auto input = extract_string\(params_json, "input"\)',
                            handler_source,
                        ) is None:
                            errors.append(f"{relative}: MCP render input route missing")
                if not mcp.get("scope"):
                    errors.append(f"{relative}: MCP scope missing")
            operation_id = control.get("operation_id")
            if operation_id:
                errors.append(f"{relative}: offline file command cannot claim live control: {operation_id}")
            elif not control.get("reason"):
                errors.append(f"{relative}: missing control ruling")
        except (AttributeError, KeyError, TypeError, ValueError, OSError) as exc:
            errors.append(f"{relative}: invalid ability description: {exc}")
    return errors


# ── Baseline ────────────────────────────────────────────────────────────


@dataclass
class Baseline:
    """Allow-list of intentional CLI ↔ MCP parity gaps."""

    cli_only: dict[str, str] = field(default_factory=dict)
    mcp_only: dict[str, str] = field(default_factory=dict)


def load_baseline(path: Path) -> Baseline:
    """Load the parity baseline from ``cli_mcp_parity_baseline.json``.

    Missing file → empty baseline. Malformed JSON → raise ``ValueError``;
    silently swallowing it would mask drift.
    """
    if not path.exists():
        return Baseline()
    raw = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(raw, dict):
        raise ValueError(f"baseline must be a JSON object: {path}")
    cli_only = raw.get("cli_only", {}) or {}
    mcp_only = raw.get("mcp_only", {}) or {}
    if not isinstance(cli_only, dict) or not isinstance(mcp_only, dict):
        raise ValueError(f"baseline cli_only/mcp_only must be objects: {path}")
    return Baseline(cli_only=cli_only, mcp_only=mcp_only)


# ── Parity computation ──────────────────────────────────────────────────


def cli_to_mcp_name(cli_name: str) -> str:
    """Map a hyphenated CLI command to its expected MCP tool name."""
    return "pulp_" + cli_name.replace("-", "_")


def mcp_to_cli_name(mcp_name: str) -> str:
    """Map a ``pulp_xxx`` MCP tool back to its expected CLI command."""
    if not mcp_name.startswith("pulp_"):
        return mcp_name
    return mcp_name[len("pulp_"):].replace("_", "-")


@dataclass
class Diff:
    cli_commands: set[str]
    mcp_tools: set[str]
    new_cli_only: set[str]   # CLI commands without MCP & not in baseline → fail
    new_mcp_only: set[str]   # MCP tools without CLI & not in baseline → warn
    accepted_cli_only: set[str]  # in baseline, present in CLI today
    accepted_mcp_only: set[str]  # in baseline, present in MCP today
    stale_cli_only_baseline: set[str]  # baseline entry whose CLI command vanished
    stale_mcp_only_baseline: set[str]  # baseline entry whose MCP tool vanished


def compute_diff(
    cli_commands: set[str], mcp_tools: set[str], baseline: Baseline
) -> Diff:
    # Forward direction: CLI → MCP. Package-manager commands are excluded
    # from the parity surface (they live in their own dispatch lane).
    eligible_cli = cli_commands - PARITY_EXCLUDED_COMMANDS
    cli_without_mcp = {c for c in eligible_cli if cli_to_mcp_name(c) not in mcp_tools}
    accepted_cli_only = cli_without_mcp & set(baseline.cli_only)
    new_cli_only = cli_without_mcp - set(baseline.cli_only)

    # Reverse direction: MCP → CLI. Anything starting with "pulp_audio_",
    # "pulp_inspect_", "pulp_get_view_tree", "pulp_simulate_click",
    # "pulp_screenshot" intentionally has no CLI parent — covered by the
    # baseline. New MCP-only tools also flag, but at warning level.
    mcp_without_cli = {
        m for m in mcp_tools if mcp_to_cli_name(m) not in cli_commands
    }
    accepted_mcp_only = mcp_without_cli & set(baseline.mcp_only)
    new_mcp_only = mcp_without_cli - set(baseline.mcp_only)

    stale_cli_baseline = set(baseline.cli_only) - cli_without_mcp
    stale_mcp_baseline = set(baseline.mcp_only) - mcp_without_cli

    return Diff(
        cli_commands=cli_commands,
        mcp_tools=mcp_tools,
        new_cli_only=new_cli_only,
        new_mcp_only=new_mcp_only,
        accepted_cli_only=accepted_cli_only,
        accepted_mcp_only=accepted_mcp_only,
        stale_cli_only_baseline=stale_cli_baseline,
        stale_mcp_only_baseline=stale_mcp_baseline,
    )


# ── Output helpers ──────────────────────────────────────────────────────


def _color(code: str, text: str, *, enabled: bool) -> str:
    if not enabled:
        return text
    return f"\033[{code}m{text}\033[0m"


def render_text(diff: Diff, *, color: bool, mode: str) -> str:
    out: list[str] = []
    out.append("CLI ↔ MCP Parity Check")
    out.append("=" * 50)
    out.append(
        f"  CLI commands : {len(diff.cli_commands)}    "
        f"MCP tools : {len(diff.mcp_tools)}"
    )
    out.append("")

    ok = _color("32", "✓", enabled=color)
    warn = _color("33", "⚠", enabled=color)
    fail = _color("31", "✗", enabled=color)

    if not diff.new_cli_only:
        out.append(
            f"  {ok} No new CLI commands without MCP exposure "
            f"(allow-list covers {len(diff.accepted_cli_only)})"
        )
    else:
        out.append(
            f"  {fail} {len(diff.new_cli_only)} new CLI command(s) without "
            f"MCP exposure or baseline entry:"
        )
        for name in sorted(diff.new_cli_only):
            out.append(f"      - {name}    "
                       f"(expected MCP tool: {cli_to_mcp_name(name)})")
        out.append("")
        out.append(
            "    To resolve: either add the corresponding tool to "
            "tools/mcp/pulp_mcp.cpp, or"
        )
        out.append(
            "    add an entry to tools/scripts/cli_mcp_parity_baseline.json "
            "with a one-line reason."
        )

    if diff.new_mcp_only:
        out.append("")
        out.append(
            f"  {warn} {len(diff.new_mcp_only)} MCP tool(s) without CLI "
            f"counterpart and not in baseline:"
        )
        for name in sorted(diff.new_mcp_only):
            out.append(f"      - {name}")
        out.append(
            "    (warning only — many MCP tools are intentionally library- or "
            "inspector-shaped and"
        )
        out.append(
            "    have no top-level CLI peer; promote the tool name into the "
            "mcp_only baseline section)"
        )

    if diff.stale_cli_only_baseline or diff.stale_mcp_only_baseline:
        out.append("")
        out.append(
            f"  {warn} Baseline contains entries whose underlying gap no "
            f"longer exists — clean these up:"
        )
        for name in sorted(diff.stale_cli_only_baseline):
            out.append(f"      - cli_only.{name}")
        for name in sorted(diff.stale_mcp_only_baseline):
            out.append(f"      - mcp_only.{name}")

    out.append("")
    if diff.new_cli_only:
        if mode == "report":
            out.append("FAIL: new CLI ↔ MCP parity gap. See above for resolution.")
        else:
            out.append("HINT: new CLI ↔ MCP parity gap. Will fail in --mode=report.")
    else:
        out.append("OK: parity check clean.")
    return "\n".join(out)


# ── CLI ─────────────────────────────────────────────────────────────────


def make_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument(
        "--mode",
        choices=("hint", "report"),
        default="report",
        help="hint: advisory (always exit 0). report: hard-fail on new gap.",
    )
    p.add_argument("--json", action="store_true", help="Emit JSON output.")
    p.add_argument(
        "--no-color",
        action="store_true",
        help="Disable ANSI color in text output.",
    )
    p.add_argument(
        "--repo-root",
        type=Path,
        default=None,
        help="Override repo root (default: walk up from cwd).",
    )
    p.add_argument(
        "--cli-source",
        type=Path,
        default=None,
        help="Override CLI source file (default: <repo>/tools/cli/pulp_cli.cpp).",
    )
    p.add_argument(
        "--mcp-source",
        type=Path,
        default=None,
        help="Override MCP source file (default: <repo>/tools/mcp/pulp_mcp.cpp).",
    )
    p.add_argument(
        "--baseline",
        type=Path,
        default=None,
        help="Override baseline file "
        "(default: <repo>/tools/scripts/cli_mcp_parity_baseline.json).",
    )
    return p


def main(argv: list[str] | None = None) -> int:
    args = make_arg_parser().parse_args(argv)

    repo = args.repo_root or find_repo_root()
    if repo is None:
        print("Error: not in a Pulp project directory", file=sys.stderr)
        return 1

    cli_source = args.cli_source or (repo / "tools" / "cli" / "pulp_cli.cpp")
    mcp_source = args.mcp_source or (repo / "tools" / "mcp" / "pulp_mcp.cpp")
    baseline_path = args.baseline or (
        repo / "tools" / "scripts" / "cli_mcp_parity_baseline.json"
    )

    if args.cli_source:
        cli_commands = extract_cli_commands(cli_source)
    else:
        cli_commands = extract_repo_cli_commands(repo, cli_source)
    mcp_tools = extract_mcp_tools(mcp_source)
    baseline = load_baseline(baseline_path)
    diff = compute_diff(cli_commands, mcp_tools, baseline)
    ability_errors = check_offline_abilities(repo)

    if args.json:
        payload = {
            "mode": args.mode,
            "cli_commands": sorted(cli_commands),
            "mcp_tools": sorted(mcp_tools),
            "new_cli_only": sorted(diff.new_cli_only),
            "new_mcp_only": sorted(diff.new_mcp_only),
            "accepted_cli_only": sorted(diff.accepted_cli_only),
            "accepted_mcp_only": sorted(diff.accepted_mcp_only),
            "stale_cli_only_baseline": sorted(diff.stale_cli_only_baseline),
            "stale_mcp_only_baseline": sorted(diff.stale_mcp_only_baseline),
            "ability_errors": ability_errors,
        }
        print(json.dumps(payload, indent=2))
    else:
        print(render_text(diff, color=not args.no_color, mode=args.mode))
        for error in ability_errors:
            print(f"ABILITY: {error}")
        if ability_errors:
            print("FAIL: offline ability coverage incomplete.")
        else:
            print("OK: offline ability coverage clean.")

    if args.mode == "report" and (diff.new_cli_only or ability_errors):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
