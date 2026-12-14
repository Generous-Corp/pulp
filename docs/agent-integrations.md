# Agent integrations

Pulp works with any coding agent. The CLI and SDK assume no particular agent,
and each integration below adds to them without replacing them.

## Layers

| Layer | What it is | Who uses it |
|---|---|---|
| CLI and SDK | The `pulp` binary and the libraries | Everyone |
| Skills (`.agents/skills/`) | One `SKILL.md` per subsystem, with its rules and traps | Claude Code and Codex read the same files |
| MCP server (`pulp-mcp`) | Typed tools for building, testing, rendering, timeline editing and live control | Any MCP client; the Claude plugin wires it up |
| Claude Code plugin | Slash commands, hooks and the MCP config | Claude Code |

The other layers build on the CLI. Slash commands call `pulp`, and most MCP
tools share their code with the matching `pulp` command. A few MCP tools keep
state that only the server holds: the timeline diff, undo and redo run on an
MCP-local `DocumentSession` and have no `pulp seq` equivalent. See
[MCP tools](#mcp-tools).

## Any agent, or none

Install the CLI with the [getting started](guides/getting-started.md) steps.
`pulp build`, `pulp test`, `pulp run` and `pulp ship` then work from any
shell or agent.

For a task that crosses subsystems, run `pulp authority list` first. It names
the owning registry or command for each area, and `pulp authority query <id>`
routes one of them, for example `pulp authority query dsp`.

## Codex

Codex reads `AGENTS.md`, which points to `CLAUDE.md`, and finds the skills in
`.agents/skills/`. There is nothing extra to install.

## Claude Code

Install the CLI first, then the plugin:

```bash
claude plugin marketplace add Generous-Corp/pulp
claude plugin install pulp
```

The plugin adds:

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
- **Slash commands** that wrap the CLI, such as `/create`, `/test`, `/run`,
  `/validate`, `/ship`, `/import-design` and `/upgrade`. The
  [plugin guide](guides/claude-code-plugin.md) lists all of them.
- **The MCP server.** Claude calls tools instead of parsing shell output.
- **Hooks.** At session start they report a missing `pulp` CLI, inject the
  worktree's lineage record and the decisions contract, and supply current
  agent instructions when the checkout's copy is stale. After edits they flag
  docs, skills and version files that may need to change with the code.

If `pulp` is not on PATH, the setup hook prints the install command, and each
slash command prints it before failing.

## MCP tools

The server's tool list is the source of truth: ask your client for it, or read
`tools/mcp/pulp_mcp.cpp`. The main groups:

- **Project tools**: `pulp_create`, `pulp_build`, `pulp_test`,
  `pulp_validate` and `pulp_status`.
- **Audio tools**: `pulp_audio_render`, `pulp_audio_compare`,
  `pulp_audio_scope` and related tools render a plugin offline and inspect the
  result.
- **Timeline tools**: 14 `pulp_timeline_*` tools open, edit, validate,
  explain, render, import and export timeline projects. Most share their code
  with `pulp seq` and `pulp render`. Diff, undo and redo are MCP-local
  `DocumentSession` operations with no `pulp seq` session command. See the
  [Timeline SDK guide](guides/timeline-sdk.md).
- **Live control**: the `pulp_control_*` tools act on one running plugin
  instance through the shared control client. `pulp_control_profiles` lists
  the static profiles. See [Capability control over MCP](guides/capability-control-mcp.md).
- **Screenshots**: for a project, call `pulp_validate` with `screenshot=true`
  or run `pulp run --headless --screenshot <png>`. `pulp_screenshot` renders
  a built-in demo, a JavaScript fixture or a Vellum authoring bundle. It does
  not capture a live plugin.

`pulp_inspect_profiles` is a deprecated alias for `pulp_control_profiles`.
Removing the legacy Inspector's discovery, RPC, mutation, evaluation and screenshot tools
was a temporary capability reduction. No alias replaces them. The
[MCP control guide](guides/capability-control-mcp.md) lists the typed
replacements.

## Why the plugin is separate

The plugin adds convenience on top of the CLI and does not install it.

- Codex, Cursor and plain-editor users need no Claude-specific install.
- The CLI updates on its own schedule with `pulp upgrade`, and the plugin has
  its own `plugin-vX.Y.Z` releases.
- The plugin contains only commands, skills, hooks and MCP config.
