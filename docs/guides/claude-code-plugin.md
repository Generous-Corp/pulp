# Claude Code Plugin

Pulp's Claude Code plugin adds slash commands, skills, hooks and the `pulp-mcp`
server. It sits on top of the CLI and does not replace it. For how this fits
with Codex and other agents, see [Agent integrations](../agent-integrations.md).

## CLI expectations

The user-facing `pulp` CLI is a Rust binary. Source builds produce
`./build/pulp`, while release installers place `pulp` and the C++ fallthrough
delegate `pulp-cpp` side by side. Slash commands and skills
should use `pulp` on PATH, or `./build/pulp` inside a source build. Use
`pulp-cpp` only for rollback/debug comparisons.

For PR/shipping workflows, agents and humans should use `shipyard pr`. Direct
`gh pr create` is a manual bypass only because it can leave the PR outside
Shipyard-managed tracking state. `pulp pr` defaults to Shipyard, while
`pulp config set pr.workflow github` and `manual` are explicit local opt-outs
for humans who do not want Shipyard in their checkout.

## Installation

### From the marketplace (recommended)

Install the Pulp CLI first so `pulp` and `pulp-mcp` are on `$PATH`, then add
the Claude Code plugin from the public marketplace:

```bash
# 1. Install the Pulp CLI and MCP binary.
curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh

# 2. Add the marketplace and install the plugin.
claude plugin marketplace add Generous-Corp/pulp
claude plugin install pulp
```

Then restart Claude Code or run `/reload-plugins` to activate.

### From a local clone (source-tree development)

If you're developing Pulp from a checkout, or testing local plugin changes,
install the plugin from that clone instead:

```bash
# Clone the repository.
git clone https://github.com/Generous-Corp/pulp.git
cd pulp

# Install the checkout into Claude Code.
claude plugin add "$PWD"
```

Then restart Claude Code or run `/reload-plugins` to activate.

## What You Get

### Slash Commands

The plugin loads every command in `.claude/commands/`. Each wraps a CLI
command or a documented workflow.

| Command | What it does |
|---------|--------------|
| `/create` | Scaffold a new plugin or app project |
| `/run` | Launch the standalone host for quick iteration |
| `/test` | Run the test suite |
| `/status` | Show project status, build state and configuration |
| `/doctor` | Check the environment and diagnose build problems |
| `/docs` | Search and browse the local documentation |
| `/validate` | Run plugin format validators and reports |
| `/ship` | Sign, notarize, package and distribute |
| `/version` | Show, bump or check SDK, CLI and plugin versions |
| `/upgrade` | Find new CLI releases, review migration notes and upgrade |
| `/design` | Describe a look and restyle the UI |
| `/import-design` | Import a design from Figma, Claude Design, HTML, Stitch, v0, Pencil, DESIGN.md or JSX |
| `/audio-harness` | Measure what a processor emits: metrics, scenarios, contracts, Audio Doctor |
| `/audio-compare` | Advisory before/after judgment of two renders |
| `/audio-inspect` | Open the developer Audio Inspector window |
| `/trace` | Profile with Perfetto and query a `.pftrace` |
| `/gpu` | Diagnose GPU health and run bounded GPU recipes |
| `/inspect` | Read static inspector profiles and audit inspector artifacts |
| `/control` | Use typed runtime-control operations on a running instance |
| `/seq` | Inspect, validate, edit, explain, import or export a timeline project |
| `/bake` | Freeze a graph into a signed `.pulpbake`, or verify one |
| `/kit` | Search, inspect, plan, apply, remove, pack or scaffold kits |
| `/content` | Validate, install, update, list, rescan, remove or reveal content packs |
| `/minos` | Measure a binary's minimum OS, or sweep consumers against an SDK |
| `/prototype-loop` | Focus mode with a watch and rebuild loop |
| `/coverage-diff` | Run the local diff-coverage check that matches CI |
| `/pr` | Open a PR with `shipyard pr` |
| `/ci` | Run CI validation and open PRs |
| `/ci-host` | Set up a Mac as a Tart VM CI host |
| `/codex-consult` | Ask Codex for a second opinion |

### Skills

The plugin loads the skills in `.agents/skills/`, which Codex also reads. A
skill activates when a request matches its description. The
[skills catalog](../reference/skills.md) lists all of them.

### Hooks

The plugin includes hooks that run automatically:

- **check-pulp-cli** (`Setup`): prints the install command when `pulp` is not on PATH. It never blocks the session.
- **inject-worktree-lineage** (`SessionStart`): warns when the worktree's lineage record says it is superseded, merged, archived or unclassified.
- **decisions-contract-pointer** (`SessionStart`) and **decisions-contract-hint** (`PostToolUse`): point to the settled CI and fleet decisions in `.agents/contract.toml` when you work on those paths.
- **docs-reminder** (`PostToolUse`): after edits under `core/`, `examples/` or `tools/cli/`, reminds you to update the documentation manifests.
- **cli-plugin-sync** (`PostToolUse`): after CLI or MCP server edits, reports version and skill drift and reminds you to check the plugin commands and skills.
- **tool-registry-reminder** (`PostToolUse`): points to the registered tools before you write a script that duplicates one.
- **inject-claude-prefs** (`SessionStart`): reads `claude.send_user_file` from `~/.pulp/config.toml` (default **on**) and, when enabled, tells the agent to surface generated image/file artifacts with the `SendUserFile` tool so they embed in the Claude app instead of being printed as a bare path. Toggle with `pulp config set claude.send_user_file off` (and `on` to re-enable).
- **claude-md-sync** (`SessionStart`, Claude and Codex): `hooks/scripts/claude_md_sync.py`. When the session starts in a Pulp checkout whose `CLAUDE.md` or `AGENTS.md` differs from the locally fetched `origin/main`, it injects one note line per file ("N commits / +X -Y lines behind origin/main; the current main version follows and takes precedence"), the headings of changed and retired sections, and as much of main's changed-section text as fits a 9,000-character cap (Claude Code replaces hook context over 10,000 characters with a preview), plus a pointer to `git show origin/main:CLAUDE.md`. It is silent when the files match, outside a Pulp checkout, or without `origin/main`. It never fetches or writes the working tree or index; the note gives the `origin/main` commit date so staleness of the last fetch is visible. Opt out with `PULP_CLAUDE_MD_SYNC=0`.

  A checkout on an old branch also carries old project hooks, and the plugin copy is only as new as its last update, so neither can run this hook where it matters most. `hooks/scripts/pulp-claude-md-sync-session` is the user-level entry point for that case: referenced from a hook config outside the checkout, it runs the copy of `claude_md_sync.py` stored at the checkout's `origin/main` (only when `origin` is Pulp's GitHub repository), so later fixes arrive without reinstalling. To enable it on a machine, run `python3 hooks/scripts/pulp_claude_md_sync_install.py` once from any current checkout. It installs the launcher into `~/.local/bin/` and adds one `SessionStart` entry (`matcher: "startup|resume"`, command `~/.local/bin/pulp-claude-md-sync-session --hook-json`) to `~/.claude/settings.json`, to every subrouter config folder under `~/.subrouter/codex/claude-proxy/`, and to `~/.codex/hooks.json` together with its Codex trust entry in `~/.codex/config.toml`. It is idempotent, rewrites a file only when the entry is missing, and never touches a file it cannot parse. After that, each session start re-runs it detached (`--sweep`), so a config folder created later is wired automatically and the launcher stays current with `origin/main`; `PULP_CLAUDE_MD_SYNC_SWEEP=0` disables the sweep. The same installer also wires any other Pulp SessionStart launcher already present in `~/.local/bin` (today `pulp-worktree-lineage-session`) into those folders; a launcher that is not installed is never wired. A `CLAUDE_CONFIG_DIR` outside those locations must be wired by hand. Duplicate copies in one session emit once. The origin match is case-insensitive.

### MCP server

The plugin ships an MCP (Model Context Protocol) server, `pulp-mcp`, that
exposes Pulp operations as callable tools, so Claude Code (and other MCP
clients) can drive them in one turn instead of multiple shell calls.

| Category | Tools |
|---|---|
| Build / test / status | `pulp_build`, `pulp_test`, `pulp_status`, `pulp_validate` (`screenshot=true` for validation editor PNGs), `pulp_create`, `pulp_docs_check`, `pulp_docs_search` |
| GPU diagnosis | `pulp_gpu_recipes` discovers all four canonical recipes by id or symptom and reports whether the matched native build can call each one; it performs no GPU work or file mutation. `pulp_gpu_doctor` performs bounded render/readback and compute/map checks. `pulp_gpu_probe` runs one callable deterministic recipe and returns typed evidence plus hash-declared artifacts. The execution tools preserve pass, completed failure, unavailable, and unverified outcomes. |
| UI rendering + interaction | `pulp_screenshot` (render demo/script UI fixtures to PNG), `pulp_simulate_click`, `pulp_get_view_tree` |
| Development Inspector | `pulp_control_profiles` provides static in-process profile metadata. `pulp_inspect_profiles` is a deprecated alias for it. `pulp_trace_start` and `pulp_trace_stop` use canonical capability control. Legacy discovery/capability/doctor, raw inspect, and Motion wrappers are not exposed. |
| Capability control | Generated `pulp_control_*` tools provide typed exact-instance operations, broker-owned grants/consent, progress, cancellation, subscriptions, resources, and ACL-checked artifact reads. See [Capability control over MCP](capability-control-mcp.md). |
| Audio model / WAV-first excerpt-find / live probe/scope JSON / display-only spectrogram + waveform PNGs / byte-layout file inspection / third-party plugin inspection + offline render / advisory before-after compare | `pulp_audio_model_list`, `pulp_audio_model_status`, `pulp_audio_model_activate`, `pulp_audio_excerpt_find`, `pulp_audio_read_bundle`, `pulp_audio_probe_json`, `pulp_audio_scope`, `pulp_audio_spectrogram`, `pulp_audio_waveform`, `pulp_audio_file_inspect`, `pulp_audio_plugin_inspect`, `pulp_audio_render`, `pulp_audio_validate`, `pulp_audio_compare` |
| Timeline project editing, history, rendering + interchange | `pulp_timeline_project_open`, `pulp_timeline_command_apply`, `pulp_timeline_diff`, `pulp_timeline_undo`, `pulp_timeline_redo`, `pulp_timeline_validate`, `pulp_timeline_explain`, `pulp_timeline_render`, `pulp_timeline_export`, `pulp_timeline_import` |
| Timeline views + devices | `pulp_timeline_view_outline`, `pulp_timeline_view_region`, `pulp_timeline_view_diff`, `pulp_timeline_device_catalog` |
| Kit manifests | `pulp_kit`, `pulp_kit_search`, `pulp_kit_validate`, `pulp_kit_inspect`, `pulp_kit_plan`, `pulp_kit_verify`, `pulp_kit_apply`, `pulp_kit_remove`, `pulp_kit_pack`, `pulp_kit_publish_check`, `pulp_kit_init` |
| Content packs | `pulp_content`, `pulp_content_validate`, `pulp_content_preview`, `pulp_content_install`, `pulp_content_update`, `pulp_content_list`, `pulp_content_rescan`, `pulp_content_remove`, `pulp_content_reveal` |

The plugin exposes static Inspector profiles as compatibility orientation and
the generated canonical `pulp_control_*` live surface. It does not expose raw
Inspector discovery or RPC. The removed set-param, evaluation, and screenshot
names have explicit grant-gated replacements; fixture-only screenshot/Motion
tools and `pulp_create` stay outside live-instance authority for the reasons in
the [MCP control guide](capability-control-mcp.md).

`pulp_gpu_doctor` resolves the installed sibling Pulp CLI from the MCP server's
own executable location, so it works outside a checkout and does not depend on
the client's current directory. Its structured result remains available when
the underlying diagnostic exits 1 or 2; clients must distinguish a completed
measurement failure from unavailable or unverified evidence instead of
collapsing every nonzero status into a generic tool failure.

`pulp_gpu_probe` likewise resolves the matched sibling CLI, accepts only the
closed callable recipe catalog, and requires an absolute artifact directory.
Exit 0 is a verified pass, exit 1 is a completed measured failure, and exit 2
is unavailable or unverified. A negative control must report the recipe's exact
declared mutation; arbitrary child-process mutation labels are rejected. The
`threejs.multi-pass.v1` enters the closed catalog only in a V8-backed build with
the hash-verified pinned Three.js runtime and authentic hardware identity; its
independent color-region oracle and seeded material mutation preserve the same
typed exit contract. Default QuickJS standalone releases retain the canonical
ID for discovery but report it non-callable. Execution requires sealed V8
delivery and Rust self-upgrades that preserve the nested runtime.

`pulp_gpu_recipes` projects the linked CPU-only catalog model directly, so it
does not require a sibling `pulp-cpp`. Its `list` action optionally filters one
exact symptom token; `show` requires a canonical recipe id. Every canonical ID
remains discoverable when GPU or an optional provider is absent, with
`callable:false`; Renderer3D becomes callable only in a GPU build that also
compiled Scene3D. Use CLI `pulp gpu recipes scaffold` for the explicit local
workspace mutation; MCP discovery is read-only.

Use `pulp_audio_probe_json` as the quick live-health check for a standalone
target. It runs the existing `pulp run --audio-probe-json` path through
`pulp-mcp` and returns structured peak/RMS, callback, clip, NaN/Inf, and device
stress counters. It is not a new MCP server and it is not an offline signal
quality analyzer; switch to Audio Doctor or a scenario render when the live
snapshot is healthy but the audio still sounds wrong.

Use `pulp_audio_scope` when an agent needs real sample-window acquisition and
measurements instead of scalar probe counters. Live target mode may open the
standalone audio device; `input_wav` mode is speakerless/offline and can also
write a PNG trace artifact for review. Both modes return `pulp.audio.scope.v1`
structured JSON.

Use `pulp_audio_file_inspect` to learn what an audio file's bytes declare before
decoding or measuring it: container, header fields, region offsets, warnings for
specification violations, and whether the in-memory decoder would accept it. It
returns the same `pulp.audio.file_inspect.v1` document as `pulp audio inspect
--json`, reads only headers (a multi-gigabyte file is as cheap as a 44-byte
one), and omits metadata text and absolute paths unless asked.

Use `pulp_audio_spectrogram` and `pulp_audio_waveform` when an agent needs to
*look* at a file: each renders a display-only PNG through the CLI verb of the
same name and returns the PNG path plus its `pulp.audio.image.v1` sidecar
(input basename and SHA-256, decoder, time range, settings, unclamped sample
peak). Long files stream through memory-mapped windows. The images never gate
anything; for numbers, use the measurement tools.

Use `pulp_audio_plugin_inspect` first when an agent does not know a third-party
plugin's host API. It loads the bundle in a disposable worker and returns every
parameter ID, plain range, default/current value and flag, plus buses, latency,
and tail. Feed those IDs to `pulp_audio_render`, which performs a second isolated
offline run (no DAW or audio device) and returns audio-analysis metrics. It can
warm up asynchronous plugins, apply one initial parameter and settle before
capture, drive one sample-timed `param`/`midi` event, append a tail, and retain a
high-resolution WAV. Set `input_signal` to any `pulp audio render --help`
stimulus, including `stepped-levels:1000,-36,-6,-36` or `pink-noise:42`.
Use the CLI when a scenario needs repeatable parameters or
MIDI events.

Call `pulp_audio_validate` with `operation: "phase"`, the captured `file`,
a matched dry `reference` and `frequencies_hz` such as `[750,6000]`.
For each checkpoint, read `availability` before using `phase_rad` or
`group_delay_samples`. Use `group_delay_expect` for a delay assertion.
Read `structuredContent.exit_code` even when `isError` is true. A failed
assertion (1) keeps its evidence. Unavailable readings (2) carry a reason.

To check a reported delay, call `pulp_audio_validate` with
`{"operation":"latency","file":"wet.wav","reference":"dry.wav","reported_samples":13}`.
Use a unity-gain path with broadband noise, or set `latency_policy` to
`"marker"` for a single pulse. Read `measured_samples` and `delta_samples`
only when their availability flags are true. Omitting the report can still
yield a measured delay, but the comparison remains unavailable (exit 2).

For a comparison gate call `pulp_audio_validate` with
`{"operation":"compare","reference":"reference.wav","file":"candidate.wav","mode":"spectral","tolerance":-60}`.
Match the rates, channels and lengths. Spectral checks the worst whole-record
magnitude difference in dBFS RMS and preserves gain. Use `mode: "null"` to
check peak sample error instead. A silent spectral pair needs an active
capture before it can yield a verdict.

For programme loudness, call the same tool with `operation: "loudness"` and
the captured `file`. The report includes integrated LUFS, LRA, sample peak and
oversampled true peak, with an `availability` entry for each reading. Optional
limits are `integrated_lufs_min`, `integrated_lufs_max`, `lra_max` and
`true_peak_max`. For example, `{"operation":"loudness","file":"levels.wav","lra_max":15}`
checks a 15 LU maximum. LRA uses separately gated three-second windows.
A measured 21 LU range returns exit 1 and preserves the number in
`structuredContent.lra_lu`. A partial final hop may be zero-padded for measurement, while
eligibility always uses the real frame count. Incomplete windows, unsupported
rates, malformed or truncated WAVs, non-finite samples and over-limit finite
samples return exit 2 with a reason. The structured report carries the shared
Doctor `schema_version`, `analyzer: "loudness"`, and basename `scenario`.
Absolute local paths are omitted from JSON reasons by default. The default
channel order is L/R/C/LFE/Ls/Rs/Lrs/Rrs for supported layouts, with LFE
excluded from BS.1770 loudness. Empty or underflowing numeric limits are
refused instead of being converted to zero.

Use `pulp_audio_compare` to get an advisory before/after **judgment** between two
WAVs (measure → compare → judge) through `pulp audio compare`. It delegates to the
opt-in Audio Quality Lab tool, level-matches, runs one axis (`profile`), and
returns the typed `quality_lab.compare.v1` report (evidence envelope + a verdict
like `regression_suspected` / `material_change_detected`). It is advisory, never a
gate; set `reference_role: golden` when the reference is the known-good baseline.
Requires `pulp tool install audio-quality-lab`. For an exact pass/fail diff use
the deterministic `pulp audio validate compare` surface instead.

The inspection/render/validate workflow is built into Pulp. Audio Quality Lab is
only the richer advisory comparison step; its absence never blocks inspection or
rendering and the compare tool returns an explicit install command.

The ten timeline editing tools are generated from the committed timeline schema
manifest. The view tools project an open session's document as bounded
outlines, regions and diffs. Seven retain stateless timeline-tool entry points; diff, undo, and
redo are MCP-local `DocumentSession` operations with no `pulp seq` session
subcommands.
Opening a project returns a bounded in-process session identifier;
pass it to command application, diff, undo, and redo to iterate without
re-reading whole documents. For command application, supply exactly one of
`project` or `session_id` with the typed command envelopes. The MCP process
admits at most 32 sessions and applies a 64 MiB aggregate admission charge equal
to twice each canonical JSON size plus
its fixed history reservation. This deterministic charge is a resource proxy,
not a direct heap measurement. Each complete encoded result is independently
capped at 64 MiB, and the oldest session is evicted first when admitting a
session would cross the count or aggregate charge. Sessions expire on eviction or process
restart, and a session whose bounded journal is full refuses the next edit
atomically. Diff reports the engine's exact dirty set and before/after revisions
for the latest successful apply, undo, or redo transition; it is not a
since-revision query. Use
`pulp_timeline_render` for deterministic Float32 WAV output, then optionally pass
before/after renders to `pulp_audio_compare` for an advisory judgment. Export
requires explicit consent for every reported lossy concept; its accepted-loss
enum is generated from the committed interchange concept authority and offers
no force or accept-all escape hatch. Set `plan_only: true` and omit `output` and
`accept_losses` to receive the canonical manifest and `required_consent`. To
publish, provide `output` and omit `plan_only` or set it to false. List each
accepted loss once. Refusal and successful export return the same manifest shape.
SMF export publishes a new artifact directory and SMF import consumes a MIDI file. DAWproject export
atomically publishes a standard `.dawproject` ZIP, and DAWproject import consumes
that container while rejecting unsafe entries before sealing referenced media
into the new canonical project directory.

The kit and content MCP tools mirror the CLI trust model. `pulp_kit_*` tools inspect, plan, verify, and apply local project-transforming artifacts only after review; `pulp_content_*` tools validate, preview, and install data-only packs for an explicit plugin. Curated dependency packages stay on `pulp add <name>`.

#### Setup

The plugin and project-local `.mcp.json` invoke the explicit path in
`PULP_MCP_BINARY` instead of relying on Claude Code to inherit an
interactive-shell `PATH`. The CLI installers persist that variable with the
full `pulp-mcp` path. The same variable selects non-default installs and source
builds on every platform without a platform shell wrapper. Restart the shell
after installation so Claude Code inherits it.

Source contributors who want Claude Code to use the checkout build can prepend
its output directory when starting Claude Code:

```sh
cmake --build build --target pulp-mcp
PULP_MCP_BINARY="$PWD/build/tools/mcp/pulp-mcp" claude
```

On Windows, set `PULP_MCP_BINARY` to the built `.exe` (including the
configuration subdirectory for a multi-config generator) before launching
Claude Code. If that path is absent, Claude Code reports the failed server
directly.

The `/status` command and `pulp_status` MCP tool include the effective
`pulp import-design` defaults, so Claude Code can see whether a checkout is
using the shipped `live/js` default or a local baked IR/C++ preference.

#### One MCP endpoint in both installation modes

This means marketplace users receive both the Pulp skills and the MCP tools.
They still need the Pulp CLI installation, which includes `pulp-mcp` and
configures `PULP_MCP_BINARY`. The root
`.mcp.json` is also the project-local configuration, and both modes resolve the
same command. Claude Code therefore identifies them as the same endpoint when
an installed plugin is used from a Pulp checkout instead of starting two Pulp
servers.

## Plugin Structure

```
pulp/
├── .claude-plugin/
│   ├── plugin.json           # Plugin manifest
│   └── marketplace.json      # Marketplace listing
├── .mcp.json                 # MCP wiring for checkout and marketplace use
├── .claude/commands/         # Slash commands, one file each
├── .agents/skills/           # Skills shared by Claude Code and Codex
└── hooks/
    ├── hooks.json            # Hook definitions
    └── scripts/              # Hook scripts
```

Skills live in `.agents/skills/` so they're shared between Claude Code and Codex CLI. Both agents read from the same location, and the `/kit` and `/content` slash commands point agents at the same inspect/preview/approve/apply workflows documented here.

### Kit Manifests

The plugin includes a `kits` skill for reusable Pulp-native source, UI, template, validation, graph, and native-component artifacts.

Why it matters:

- developers can share real Pulp building blocks instead of copy-pasted examples;
- users see capabilities, licenses, files, and project changes before approval;
- agents can inspect and plan without running untrusted package code.

```bash
pulp kit validate <path>
pulp kit search <query> --root <dir> --lane kit --json
pulp kit search <query> --root <dir> --lane content --json
pulp kit inspect <path> --json
pulp kit plan <path> --json
pulp kit verify <path> --json
pulp kit verify <path> --execute-screenshots --json
pulp kit apply <path> --yes
pulp kit remove <kit-id> --yes
pulp kit pack <path> --output <file>
pulp kit publish <path> --dry-run --json
pulp kit publish <path> --dry-run --registry-manifest <file> --json
pulp kit init --kind source --id com.example.my-kit
pulp create "Kit Gain" --template <template-kit-dir> --no-build --ci
```

Keep the trust boundary simple:

- `pulp add <name>` is only for curated dependency packages from the Pulp registry.
- `pulp kit ...` is for local or external artifacts that may transform a project.
- `pulp kit search` is local discovery only. It does not fetch and does not make a result trusted.
- `content-pack` manifests can be searched, validated, and inspected for classification, but `pulp kit plan/apply/publish` rejects them. Use `pulp content ...` for data-only packs.

The agent workflow is inspect, plan, verify, approve, apply. Validate/inspect/plan/pack/publish dry-run are metadata-only: no package CMake, JavaScript, scripts, dynamic libraries, remote search, or content installers. `.pulpkit` and `.pulpcontent` archives must include `files.sha256.json`; every payload file must be listed and hash-matched before the manifest is trusted.

Validation is valuable because it catches license, SDK, C++ standard, internal-module, tampered-evidence, and missing-review problems before any project CMake changes. `pulp kit apply --yes` writes only reviewed owned files (`.pulp/kits.lock.json`, generated CMake scaffolding, and declared files under `pulp-kits/<kit-id>/`). Dependency packages declared by a kit resolve only through the existing curated `pulp add <id>` path. `pulp create --template <template-kit-dir>` validates an explicit local template kit and never installs dependencies implicitly.

Evidence rules to surface before apply:

- Agent-authored kits need `authoring.humanReview.reviewed = true` before publish dry-run can pass.
- Template kits need `validation.generatedProjectDiffs`.
- UI kits need screenshot profiles/reports; run `pulp kit verify` after plan review, and use `--execute-screenshots` only when rendered artifacts are explicitly needed.
- Graph/native kits need exported fixtures/files plus explicit realtime claims (`processSafe`, `allocatesInProcess`, `locksInProcess`); verification must not load dynamic libraries.

### Content Packs

The plugin includes a `content` skill for data-only packs installed into an existing plugin's user content directory.

Why it matters:

- plugin authors ship presets, themes, samples, and wavetables without custom installers;
- users can validate, see reload/restart expectations, and remove packs without losing their own presets;
- agents match packs to plugins through runtime capabilities before install.

```bash
pulp content validate <path> --json
pulp content preview <path> --plugin-runtime <manifest> --json
pulp content install <path> --plugin <plugin-id> --yes
pulp content update <path> --plugin <plugin-id> --yes
pulp content list --plugin <plugin-id> --json
pulp content rescan --json
pulp content reveal <package-id> --plugin <plugin-id> --version <version>
pulp content remove <package-id> --plugin <plugin-id> --version <version> --yes
```

Content packs are not curated dependency packages and do not transform projects. The workflow is validate, preview compatibility and reload policy, approve, install or update. Install/update/remove require explicit approval and never execute package CMake, JavaScript, scripts, or dynamic libraries. `.pulpcontent` archives must include `files.sha256.json`; every payload file must be listed and hash-matched before preview, install, or update.

The value for plugin authors is a standard expansion-pack path. Users see the target plugin, install location, and reload/rescan/restart expectation before approval, and removal deletes only the installed pack root. User-created presets remain in the plugin's normal user preset path.

Runtime plugins opt in through `ContentRegistry` or `PresetManager`. Prefer `pulp_add_plugin(... CONTENT_CAPABILITIES ... CONTENT_KINDS ... CONTENT_HOT_RELOAD_KINDS ... CONTENT_MANUAL_RESCAN_KINDS ...)`, which generates `pulp.plugin-runtime.json` for agents, previews, and `ValidationHarness::validate_plugin_runtime_manifest(...)`.

```cmake
pulp_add_plugin(MySynth
    ...
    CONTENT_CAPABILITIES content.presets.v1
    CONTENT_KINDS presets
    CONTENT_HOT_RELOAD_KINDS presets)
```

## Staying in Sync

The `cli-plugin-sync` hook alerts you when the CLI C++ tables, Rust front-end
command enum, or MCP server (`tools/mcp/pulp_mcp.cpp`) are modified. This is a
reminder to check whether commands, skills, or hooks need matching updates.

When adding a new CLI command, consider whether it should also become a slash command or skill.
