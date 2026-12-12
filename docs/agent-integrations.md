# Agent integrations

Pulp is designed to work with any AI coding agent. Nothing about the
SDK or CLI assumes a specific agent. Editor integrations are additive.

## Layers

| Layer | What it is | Who needs it |
|---|---|---|
| **Pulp CLI + SDK** | The framework itself: `pulp` binary + libraries | **Everyone.** Universal foundation. |
| **Skills** (`.agents/skills/`) | Markdown SKILL.md files that document subsystems | Auto-loaded by both Claude Code and Codex |
| **Slash commands** (`.claude/commands/`) | Claude Code shortcuts like `/build`, `/ship` | Claude Code users only |
| **MCP server** (`tools/mcp/pulp-mcp`) | Native tools (build/test/inspect) for MCP-aware agents | Currently Claude Code; extensible |

## What each agent gets out of the box

### Bare CLI (no agent, or any agent)

**macOS / Linux**

```bash
curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh
pulp create my-plugin && cd my-plugin && pulp run
```

**Windows (PowerShell)**

```powershell
irm https://www.generouscorp.com/pulp/install.ps1 | iex
pulp create my-plugin
cd my-plugin
pulp run
```

The macOS/Linux installer normally adds the matching SDK after the CLI; the
Windows installer currently installs the CLI only. Check `pulp sdk status` and
run `pulp sdk install` if no matching SDK is listed. With that SDK present,
`pulp build`, `pulp test`, `pulp run`, and `pulp ship` are available; type
completion and AI assistance are whatever your editor provides.

When a task spans subsystems, start with `pulp authority list`, then route an
exact ID or alias with `pulp authority query dsp` or
`pulp authority query timeline`.

### Codex

Codex automatically reads `AGENTS.md` (which redirects to `CLAUDE.md`)
and discovers `.agents/skills/` for subsystem-specific guidance —
audio formats, view system, CI flow, hosting other plugins. Same
skills the Claude Code plugin exposes; no separate install.

```bash
# Same CLI install as above — Codex picks up the skills automatically
curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh
```

On Windows, use the PowerShell installer from the bare CLI section.

### Claude Code (with the optional plugin)

Install Pulp CLI first (above), then add the plugin for slash-command
shortcuts and the native MCP server:

```bash
claude plugin marketplace add Generous-Corp/pulp
claude plugin install pulp
```

The plugin extends Claude Code with:

- **Slash commands**: `/build`, `/test`, `/create`, `/design`, `/ship`,
  `/import-design`, `/version`, `/upgrade` — convenience wrappers over
  the CLI.
- **MCP server**: Claude can call build/test and other installed tools as MCP
  calls instead of shell-and-parse. Live plugin work uses the generated,
  exact-instance `pulp_control_*` tools over the shared control client; see
  [Capability control over MCP](guides/capability-control-mcp.md).
  `pulp_control_profiles` is the canonical static profile metadata tool.
  `pulp_inspect_profiles` remains a compatibility alias until Pulp 0.800.0 on
  2026-10-01. Legacy raw Inspector discovery and RPC are not exposed.
  For project screenshot artifacts, call `pulp_validate` with
  `screenshot=true` or run `pulp run --headless --screenshot <png>`;
  both use the same capture contract documented for the CLI. The
  `pulp_screenshot` MCP tool is a demo/script fixture renderer, not a
  live plugin capture API.
  Timeline projects have five native tools:
  `pulp_timeline_project_open`, `pulp_timeline_command_apply`,
  `pulp_timeline_validate`, `pulp_timeline_explain`, and
  `pulp_timeline_render`. For a region bounce, pass optional `start_tick`,
  `end_tick`, and `tail_frames`. With `stems: true`, `output` is a new
  directory for the aligned master and track WAVs. These tools share the
  implementation used by `pulp seq` and
  `pulp render`; the [Timeline SDK guide](guides/timeline-sdk.md) shows the
  end-to-end typed-command workflow and which realtime features remain C++ SDK
  responsibilities.
- **Timeline skill**: requests about arrangements, clips, tempo/meter,
  automation, takes and comps, freeze, capture, journals, playback, or
  DAWproject import load the subsystem playbook. The skill selects CLI, MCP, or
  C++ rather than implying that realtime capture or device I/O is an MCP
  operation.
- **Setup hook**: when a Claude Code session starts in a project that
  has the plugin installed but `pulp` is not on PATH, prints a
  one-time install banner. Informational, never blocks the session.

If `pulp` is missing when a slash command is invoked, the command
itself also prints the install command before failing. Pulp CLI is
always the dependency the plugin sits on top of.

The period after legacy Inspector authority deletion was an intentional
temporary capability reduction. Phases 4–7 retain the canonical replacement
work: trusted launch and host adapters, broker-routed typed execution, client
migration, and shipping proof. The old Inspector mutation, evaluation, and
screenshot tool names were removed without a read-only alias. Their canonical
replacements and the disposition of `pulp_create` and fixture-only Motion tools
are published in the MCP control guide. Trace start/stop and all generated
broker-authorizable live operations use canonical control and never fall back
to the legacy transport; registry entries without a broker authority path are
omitted.

## Why the split

The Claude plugin is a **convenience layer**, not the primary install.
Splitting it from the CLI:

- Means Codex / Cursor / bare-editor users aren't blocked on a
  Claude-specific install.
- Lets the CLI ship updates on its own cadence (`pulp upgrade`)
  independent of the plugin's release cycle (`plugin-vX.Y.Z` tags).
- Keeps the marketplace listing honest — the plugin is what it says
  it is (commands + skills + MCP), not a CLI installer in disguise.

If you have feedback on integrations for an agent we haven't covered
yet, open an issue with the `agent-integration` label.
