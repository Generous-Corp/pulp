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
from pathlib import Path, PurePath

from cli_command_inventory import extract_rust_commands_from_main as extract_rust_commands
from gate_common import strip_c_comments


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
OFFLINE_ABILITIES = {
    "audio/render.yaml": ("audio render", "tools/cli/cmd_audio_render.cpp", "docs/reference/cli.md", ("pulp_audio_render", None)),
    "audio/validate-loudness.yaml": ("audio validate doctor", "tools/cli/cmd_audio_validate.cpp",
                                    "docs/reference/cli.md", ("pulp_audio_validate", "loudness")),
    "graph/catalog.yaml": ("graph catalog", "tools/cli/cmd_graph.cpp", "docs/reference/cli.md", ("pulp_graph", "catalog")),
    "graph/render.yaml": ("graph render", "tools/cli/cmd_graph.cpp", "docs/reference/cli.md", ("pulp_graph", "render")),
    "music/drum-hit.yaml": ("music drum hit", "tools/cli/cmd_music.cpp", "docs/reference/cli.md", None),
    "music/rules-check.yaml": ("music rules check", "tools/cli/cmd_music.cpp", "docs/reference/cli.md", None),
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

    content = strip_c_comments(cli_cpp.read_text(encoding="utf-8"), keep_strings=True)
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


def ability_page_name(relative: PurePath) -> str:
    return relative.as_posix()


def unique_json_object(pairs: list[tuple[str, object]]) -> dict[str, object]:
    result: dict[str, object] = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def check_offline_abilities(repo: Path, cli_commands: set[str] | None = None) -> list[str]:
    """Check documented offline command coverage without claiming broker authority."""
    errors: list[str] = []
    ability_root = repo.resolve() / "docs" / "abilities"
    expected = OFFLINE_ABILITIES.keys()
    actual = {ability_page_name(path.relative_to(ability_root)) for path in ability_root.rglob("*")
              if path.suffix in {".yaml", ".yml"}}
    for missing in sorted(expected - actual):
        errors.append(f"missing ability description: {missing}")
    for unexpected in sorted(actual - expected):
        errors.append(f"unexpected ability description: {unexpected}")

    def source_text(relative: str, field: str, directory: str = ".") -> str:
        try:
            path = (repo / relative).resolve()
            if path.is_relative_to(repo.resolve() / directory) and path.is_file():
                return path.read_text(encoding="utf-8")
            errors.append(f"{field} source missing or outside {directory}: {relative}")
        except (OSError, RuntimeError, ValueError) as exc:
            errors.append(f"{field} source unreadable: {relative}: {exc}")
        return ""

    def nonblank(value: object) -> bool:
        return isinstance(value, str) and bool(value.strip())

    def fields(row: object, label: str, strings: str = "", other: str = "") -> None:
        if not isinstance(row, dict):
            raise ValueError(f"{label} must be an object")
        unknown = row.keys() - set(strings.split() + other.split())
        if unknown:
            raise ValueError(f"unknown {label} fields: {', '.join(sorted(unknown))}")
        for key in strings.split():
            if not nonblank(row.get(key)):
                raise ValueError(f"{label}.{key} must be a non-blank string")

    inventory_text = source_text("docs/status/cli-commands.yaml", "CLI inventory")
    section = re.search(r"^commands:[ \t]*\n(.*?)(?=^[^ \t#\n]|\Z)",
                        inventory_text, re.MULTILINE | re.DOTALL)
    blocks = re.findall(r"^  - name: ([\w-]+)[ \t]*$(.*?)(?=^  - name: |\Z)",
                        section[1] if section else "", re.MULTILINE | re.DOTALL)
    inventory = dict(blocks)
    if len(inventory) != len(blocks):
        errors.append("duplicate CLI inventory command")
    if cli_commands is None:
        cli_commands = extract_repo_cli_commands(repo)
    if not inventory:
        errors.append("CLI inventory is missing or empty")
    if not cli_commands:
        errors.append("CLI registration inventory is empty")
    for name in sorted(cli_commands - inventory.keys()):
        errors.append(f"CLI command missing from full inventory: {name}")
    for name in sorted(inventory.keys() - cli_commands):
        errors.append(f"inventory command has no CLI registration: {name}")

    def inventory_has_route(command: str) -> bool:
        parent, _, child = command.partition(" ")
        heading = "args" if parent == "graph" else "subcommands"
        block = re.search(rf"^    {heading}:[ \t]*$\n((?:^      [^\n]*\n?|^\n)*)",
                          inventory.get(parent, ""), re.MULTILINE)
        item = "operation" if parent == "graph" else child
        if not block or not re.search(rf"^      - name: {re.escape(item)}[ \t]*$", block[1], re.MULTILINE):
            return False
        if parent != "graph":
            return True
        graph = strip_c_comments(source_text("tools/cli/cmd_graph.cpp", "graph dispatch", "tools/cli"),
                                 keep_strings=True)
        return child in re.findall(r'\bif\s*\(\s*op\s*==\s*"([\w-]+)"', graph)

    mcp_source = strip_c_comments(source_text("tools/mcp/pulp_mcp.cpp", "MCP registration"),
                                  keep_strings=True)
    listing = re.search(r"^std::string pulp_mcp::server::tools_list_json\(\) \{\n(.*?)^\}",
                        mcp_source, re.MULTILINE | re.DOTALL)

    def check_mcp(mcp: object, projection: tuple[str, str | None]) -> None:
        name, expected_operation = projection
        fields(mcp, "mcp", "tool scope", "operation")
        if mcp["tool"] != name:
            raise ValueError(f"mcp.tool must be {name}")
        descriptors = re.findall(rf'^\s*out\s*\+=\s*R"JSON\((\{{"name":"{name}".*\}}),\)JSON";',
                                 listing[1] if listing else "", re.MULTILINE)
        if len(descriptors) != 1:
            raise ValueError(f"MCP tools/list descriptor {'ambiguous' if descriptors else 'missing'}: {name}")
        schema = json.loads(descriptors[0], object_pairs_hook=unique_json_object)["inputSchema"]
        properties = schema.get("properties", {}) if isinstance(schema, dict) else None
        operation_schema = properties.get("operation", {}) if isinstance(properties, dict) else None
        if not isinstance(operation_schema, dict) or schema.get("type") != "object":
            raise ValueError(f"invalid MCP input schema: {name}")
        operation = mcp.get("operation")
        if "enum" in operation_schema:
            enum = operation_schema["enum"]
            if not isinstance(enum, list) or not enum or not all(map(nonblank, enum)):
                raise ValueError(f"invalid MCP operation enum: {name}")
            if not nonblank(operation):
                raise ValueError("mcp.operation must be a non-blank string")
            if operation not in enum:
                raise ValueError(f"MCP operation not listed: {operation}")
        elif "operation" in mcp:
            raise ValueError(f"mcp.operation has no schema enum: {name}")
        if operation != expected_operation:
            raise ValueError(f"mcp.operation must be {expected_operation}")

    for relative in sorted(expected & actual):
        command, help_path, reference_path, projection = OFFLINE_ABILITIES[relative]
        try:
            ability = json.loads(source_text(f"docs/abilities/{relative}", "ability", "docs/abilities"),
                                 object_pairs_hook=unique_json_object)
            strings = "id summary command example" + (" mcp_reason" if projection is None else "")
            fields(ability, "ability", strings, "intents help reference mcp control")
            intents = ability.get("intents")
            if not isinstance(intents, list) or not intents or not all(map(nonblank, intents)):
                raise ValueError("ability.intents must be a non-empty list of non-blank strings")
            if ability["command"] != command:
                raise ValueError(f"ability.command must be {command}")
            example = ability["example"]
            if not example.startswith(f"pulp {command} "):
                errors.append(f"{relative}: example does not call its command")
            if not inventory_has_route(command):
                errors.append(f"{relative}: command missing from CLI inventory: {command}")
            help_row, reference = ability["help"], ability["reference"]
            fields(help_row, "help", "path marker")
            fields(reference, "reference", "path marker")
            help_text = strip_c_comments(source_text(help_row["path"], "help", "tools/cli"), keep_strings=True)
            reference_text = source_text(reference["path"], "reference", "docs/reference")
            if help_row["path"] != help_path or reference["path"] != reference_path:
                errors.append(f"{relative}: help.path and reference.path must match the ability table")
            if help_row["marker"] not in help_text:
                errors.append(f"{relative}: CLI help marker missing")
            if reference["marker"] not in reference_text or example not in reference_text:
                errors.append(f"{relative}: reference example or marker missing")
            control = ability["control"]
            fields(control, "control", other="operation_id reason")
            if "operation_id" not in control or control["operation_id"] is not None:
                errors.append(f"{relative}: offline file command cannot claim live control (expected null)")
            elif not nonblank(control.get("reason")):
                errors.append(f"{relative}: missing control ruling")
            if projection is not None:
                check_mcp(ability["mcp"], projection)
            elif ability["mcp"] is not None:
                raise ValueError("CLI-only ability requires mcp to be null")
        except (AttributeError, KeyError, TypeError, ValueError, OSError, RuntimeError) as exc:
            errors.append(f"{relative}: {exc}")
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
    ability_errors = check_offline_abilities(repo, cli_commands)
    if args.cli_source and not cli_commands:
        ability_errors.append(f"selected CLI source missing or empty: {cli_source}")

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
